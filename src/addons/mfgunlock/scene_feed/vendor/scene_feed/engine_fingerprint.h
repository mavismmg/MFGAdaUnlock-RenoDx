#pragma once
// discovery.1 (V1.8): which engine a game is built on, from what lies beside its executable and what the process has
// loaded. Free of every API and of the file system: scene_feed/discovery.cpp gathers an Observation, Identify decides,
// and tests/scene_feed/engine_fingerprint_tests.cpp feeds it layouts recorded from installed games (5 Dec 2026).
//
// The signatures are data (kSignatures below), one piece of evidence a line, so a new engine is a few lines and a script
// can run the same table over a folder of games. An engine is "known" with two pieces of evidence of which at least one
// is strong, "likely" with one strong piece, and not claimed on weak evidence alone. A file beside the executable is
// evidence only when the running executable owns it: <stem>_Data and <stem>.pck are named after it, and a module counts
// only when it is loaded (The Forest keeps the VR executable's 2017.4 UnityPlayer.dll beside its Unity 5.6 one).
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scene_feed::engine_fingerprint
{
// Where a signature looks. Every place is a list of lowercased names; a folder's name ends with a backslash.
enum class Place : uint32_t
{
    eExe = 0,      // the executable's file name (one name)
    eExeDir,       // the executable's folder
    eRoot,         // the game's root: the executable's folder, climbed out of bin, x64, Binaries, Win64 ... (two levels)
    eData,         // <stem>_Data beside the executable (Unity)
    eManaged,      // <stem>_Data\Managed (Unity on Mono)
    eProject,      // the executable's folder's grandparent when it is ...\Binaries\<platform> (Unreal's project folder)
    eInstall,      // the project folder's parent (Unreal's install root, with Engine\ beside the project)
    eModule,       // modules loaded in the process (file names)
    eWindow,       // the class name of the game's window (one name)
    eLayout,       // "binaries" when the executable sits in a Binaries\<platform> folder
    eBranch,       // Unreal Engine's build branch found in the image ("++ue4+release-4.21")
    eCount
};

struct Observation
{
    std::vector<std::string> places[size_t(Place::eCount)];
    std::string stem;              // the executable's name without its extension, lowercased
    std::string unityHeader;       // the first bytes of <stem>_Data\globalgamemanagers, or of data.unity3d
    std::string unrealBranch;      // as found, case kept ("++UE4+Release-4.21")
    std::string fileVersion;       // the executable's version resource ("4.27.2.0")

    std::vector<std::string>& operator[](Place place) { return places[size_t(place)]; }
    const std::vector<std::string>& operator[](Place place) const { return places[size_t(place)]; }
};

// engine, weight (strong | weak), place, pattern. '*' matches any run of characters, {stem} stands for the
// executable's stem. Engines are tried in this order when two score the same.
inline constexpr char kSignatures[] = R"SIG(
unity          strong  exedir   {stem}_data\
unity          strong  module   unityplayer.dll
unity          strong  data     globalgamemanagers
unity          strong  data     data.unity3d
unity          weak    exedir   unitycrashhandler*.exe
unity          weak    exedir   monobleedingedge\
unity          weak    data     il2cpp_data\
unreal         strong  layout   binaries
unreal         strong  exe      *-win64-shipping.exe
unreal         strong  exe      *-wingdk-shipping.exe
unreal         strong  window   unrealwindow
unreal         strong  branch   ++ue*
unreal         weak    project  content\
unreal         weak    project  engine\
unreal         weak    install  engine\
fromsoftware   strong  exedir   *.bdt
fromsoftware   strong  exedir   *.bhd
fromsoftware   weak    exedir   regulation.bin
redengine4     strong  root     r6\
redengine4     strong  root     archive\
redengine4     weak    root     engine\
redengine3     strong  exe      witcher3.exe
redengine3     weak    root     content\
redengine3     weak    root     dlc\
frostbite      strong  exedir   engine.*retail.dll
frostbite      weak    exedir   data\
source2        strong  module   engine2.dll
source2        weak    module   rendersystem*.dll
source         strong  module   engine.dll
source         strong  module   shaderapidx*.dll
source         weak    module   tier0.dll
source         weak    exedir   platform\
re             strong  exedir   re_chunk_000.pak
godot          strong  exedir   {stem}.pck
gamemaker      strong  exedir   data.win
gamemaker      weak    exedir   audiogroup*.dat
love           strong  exedir   love.dll
love           weak    exedir   lua51.dll
creation       strong  exedir   *.ccc
creation       weak    exedir   creations\
creation       weak    exedir   *_default.ini
rage           strong  exedir   *.rpf
rage           weak    exedir   common.rpf
electron       strong  exedir   v8_context_snapshot.bin
electron       weak    exedir   chrome_100_percent.pak
python         strong  exedir   python3*.dll
python         weak    exedir   *.pyd
)SIG";

struct EngineName { const char* key; const char* name; };
inline constexpr EngineName kEngineNames[] = {
    {"unity", "Unity"}, {"unreal", "Unreal Engine"}, {"fromsoftware", "FromSoftware engine"},
    {"redengine4", "REDengine 4"}, {"redengine3", "REDengine 3"}, {"frostbite", "Frostbite"}, {"source2", "Source 2"},
    {"source", "Source"}, {"re", "RE Engine"}, {"godot", "Godot"}, {"gamemaker", "GameMaker"}, {"love", "LOVE"},
    {"creation", "Creation Engine"}, {"rage", "RAGE"}, {"electron", "Electron"}, {"python", "Python"},
};

inline const char* EngineDisplayName(std::string_view key) noexcept
{
    for (const EngineName& entry : kEngineNames)
        if (key == entry.key) return entry.name;
    return "Unknown";
}

enum class Confidence : uint32_t { eNone = 0, eLikely = 1, eKnown = 2 };
inline const char* ConfidenceName(Confidence confidence) noexcept
{
    switch (confidence)
    {
    case Confidence::eKnown: return "known";
    case Confidence::eLikely: return "likely";
    default: return "none";
    }
}

struct Signature
{
    std::string engine;
    bool strong = false;
    Place place = Place::eExeDir;
    std::string pattern;
};

inline bool PlaceFromName(std::string_view name, Place& place) noexcept
{
    struct Entry { const char* name; Place place; };
    static constexpr Entry kPlaces[] = {
        {"exe", Place::eExe}, {"exedir", Place::eExeDir}, {"root", Place::eRoot}, {"data", Place::eData},
        {"managed", Place::eManaged}, {"project", Place::eProject}, {"install", Place::eInstall},
        {"module", Place::eModule}, {"window", Place::eWindow}, {"layout", Place::eLayout}, {"branch", Place::eBranch},
    };
    for (const Entry& entry : kPlaces)
        if (name == entry.name) { place = entry.place; return true; }
    return false;
}

inline const char* PlaceName(Place place) noexcept
{
    switch (place)
    {
    case Place::eExe: return "exe";
    case Place::eExeDir: return "exedir";
    case Place::eRoot: return "root";
    case Place::eData: return "data";
    case Place::eManaged: return "managed";
    case Place::eProject: return "project";
    case Place::eInstall: return "install";
    case Place::eModule: return "module";
    case Place::eWindow: return "window";
    case Place::eLayout: return "layout";
    case Place::eBranch: return "branch";
    default: return "?";
    }
}

// The table, parsed once. A malformed line is left out (the tests check that none is).
inline std::vector<Signature> ParseSignatures(std::string_view text, size_t* malformed = nullptr)
{
    std::vector<Signature> out;
    size_t bad = 0;
    while (!text.empty())
    {
        const size_t end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (const size_t hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
        std::string_view fields[4];
        size_t count = 0;
        while (!line.empty() && count < 5)
        {
            const size_t start = line.find_first_not_of(" \t\r");
            if (start == std::string_view::npos) break;
            line = line.substr(start);
            const size_t stop = line.find_first_of(" \t\r");
            const std::string_view field = line.substr(0, stop);
            if (count < 4) fields[count] = field;
            ++count;
            line = stop == std::string_view::npos ? std::string_view{} : line.substr(stop);
        }
        if (count == 0) continue;
        Signature signature;
        if (count != 4 || (fields[1] != "strong" && fields[1] != "weak") || !PlaceFromName(fields[2], signature.place))
        {
            ++bad;
            continue;
        }
        signature.engine = std::string(fields[0]);
        signature.strong = fields[1] == "strong";
        signature.pattern = std::string(fields[3]);
        out.push_back(std::move(signature));
    }
    if (malformed) *malformed = bad;
    return out;
}

inline const std::vector<Signature>& Signatures()
{
    static const std::vector<Signature> signatures = ParseSignatures(kSignatures);
    return signatures;
}

inline char Lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

inline std::string LowerCopy(std::string_view text)
{
    std::string out(text);
    for (char& c : out) c = Lower(c);
    return out;
}

// '*' matches any run of characters (none included); everything else matches itself, case ignored.
inline bool Glob(std::string_view pattern, std::string_view name) noexcept
{
    size_t p = 0, n = 0, starP = std::string_view::npos, starN = 0;
    while (n < name.size())
    {
        if (p < pattern.size() && pattern[p] == '*') { starP = p++; starN = n; }
        else if (p < pattern.size() && Lower(pattern[p]) == Lower(name[n])) { ++p; ++n; }
        else if (starP != std::string_view::npos) { p = starP + 1; n = ++starN; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

inline std::string Expand(std::string_view pattern, std::string_view stem)
{
    std::string out;
    const size_t at = pattern.find("{stem}");
    if (at == std::string_view::npos) return std::string(pattern);
    out.append(pattern.substr(0, at));
    out.append(stem);
    out.append(pattern.substr(at + 6));
    return out;
}

// The first name in `place` the pattern matches, or nullptr.
inline const std::string* Match(const Observation& observation, const Signature& signature)
{
    const std::string pattern = Expand(signature.pattern, observation.stem);
    for (const std::string& name : observation[signature.place])
        if (Glob(pattern, name)) return &name;
    return nullptr;
}

struct Verdict
{
    std::string engine;            // a key of kEngineNames, or "" when no engine is claimed
    Confidence confidence = Confidence::eNone;
    int score = 0;                 // strong = 2, weak = 1
    uint32_t strong = 0, weak = 0;
    std::string evidence;          // "place:name place:name ..." of the winning engine
    std::string runnerUp;          // the next engine with evidence, and its score ("" when none)
    int runnerUpScore = 0;
    std::string version;           // "2019.4.36f1", "4.21"; "" when not read
    std::string flavour;           // Unity: "mono" | "il2cpp"; Unreal: "ue4" | "ue5"
    std::string pipeline;          // Unity on Mono: "built-in" | "urp" | "hdrp"
};

// "2019.4.36f1", "5.6.5p4", "6000.3.23f1": the first version-shaped run in a Unity file header (the "5.x.x" of a
// UnityFS bundle has no letter and is passed over).
inline std::string UnityVersion(std::string_view header)
{
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    for (size_t start = 0; start < header.size(); ++start)
    {
        if (!digit(header[start]) || (start > 0 && (digit(header[start - 1]) || header[start - 1] == '.'))) continue;
        size_t at = start;
        bool shaped = true;
        for (int part = 0; part < 3 && shaped; ++part)
        {
            const size_t first = at;
            while (at < header.size() && digit(header[at]) && at - first < 4) ++at;
            if (at == first) shaped = false;
            else if (part < 2) { if (at < header.size() && header[at] == '.') ++at; else shaped = false; }
        }
        if (!shaped || at >= header.size()) continue;
        const char kind = header[at];
        if (kind != 'a' && kind != 'b' && kind != 'f' && kind != 'p' && kind != 'x') continue;
        size_t end = at + 1;
        while (end < header.size() && digit(header[end]) && end - at <= 3) ++end;
        if (end == at + 1) continue;
        return std::string(header.substr(start, end - start));
    }
    return {};
}

// "++UE4+Release-4.21" -> "4.21"; flavour "ue4". Empty when the text is not a release branch.
inline std::string UnrealVersion(std::string_view branch, std::string* flavour = nullptr)
{
    const std::string lower = LowerCopy(branch);
    const size_t ue = lower.find("++ue");
    if (ue == std::string::npos || ue + 4 >= lower.size()) return {};
    const char major = lower[ue + 4];
    if (major < '1' || major > '9') return {};
    if (flavour) *flavour = std::string("ue") + major;
    const size_t release = lower.find("release-", ue);
    if (release == std::string::npos) return {};
    size_t end = release + 8;
    while (end < lower.size() && ((lower[end] >= '0' && lower[end] <= '9') || lower[end] == '.')) ++end;
    std::string version = lower.substr(release + 8, end - release - 8);
    while (!version.empty() && version.back() == '.') version.pop_back();
    return version;
}

// gameprofile.1: Unreal Engine writes its own version into the version resource of a game that sets none ("4.27.2.0",
// "5.4.4.0"). Of the eight Unreal games without a branch in their image in the logs up to 22 Dec 2026, five carry it. Only
// for a game already known to be Unreal's: a game's own version looks the same. A round "4.0.0.0" or "5.0.0.0" is taken
// for the game's own. Empty when it is not one of the engine's.
inline std::string UnrealFileVersion(std::string_view fileVersion, std::string* flavour = nullptr)
{
    uint32_t part[4]{};
    size_t at = 0;
    for (int index = 0; index < 4; ++index) {
        const size_t first = at;
        while (at < fileVersion.size() && fileVersion[at] >= '0' && fileVersion[at] <= '9' && at - first < 5)
            part[index] = part[index] * 10 + uint32_t(fileVersion[at++] - '0');
        if (at == first) return {};
        if (index < 3 ? at >= fileVersion.size() || fileVersion[at++] != '.' : at != fileVersion.size()) return {};
    }
    const bool four = part[0] == 4 && part[1] <= 27, five = part[0] == 5 && part[1] <= 9;
    if ((!four && !five) || part[2] > 9 || part[3] || (!part[1] && !part[2])) return {};
    if (flavour) *flavour = four ? "ue4" : "ue5";
    return std::to_string(part[0]) + "." + std::to_string(part[1]);
}

inline bool Has(const Observation& observation, Place place, std::string_view name)
{
    for (const std::string& entry : observation[place])
        if (entry == name) return true;
    return false;
}

inline Verdict Identify(const Observation& observation)
{
    struct Tally { std::string engine; int score = 0; uint32_t strong = 0, weak = 0; std::string evidence; };
    std::vector<Tally> tallies;
    for (const Signature& signature : Signatures())
    {
        const std::string* name = Match(observation, signature);
        if (!name) continue;
        Tally* tally = nullptr;
        for (Tally& existing : tallies)
            if (existing.engine == signature.engine) { tally = &existing; break; }
        if (!tally)
        {
            tallies.push_back(Tally{signature.engine});
            tally = &tallies.back();
        }
        tally->score += signature.strong ? 2 : 1;
        (signature.strong ? tally->strong : tally->weak) += 1;
        if (!tally->evidence.empty()) tally->evidence.push_back(' ');
        tally->evidence += PlaceName(signature.place);
        tally->evidence.push_back(':');
        tally->evidence += *name;
    }
    Verdict verdict;
    const Tally* best = nullptr;
    const Tally* second = nullptr;
    for (const Tally& tally : tallies)
    {
        if (!tally.strong) continue;   // weak evidence alone claims nothing
        if (!best || tally.score > best->score) { second = best; best = &tally; }
        else if (!second || tally.score > second->score) second = &tally;
    }
    if (!best) return verdict;
    verdict.engine = best->engine;
    verdict.score = best->score;
    verdict.strong = best->strong;
    verdict.weak = best->weak;
    verdict.evidence = best->evidence;
    verdict.confidence = best->strong + best->weak >= 2 ? Confidence::eKnown : Confidence::eLikely;
    if (second)
    {
        verdict.runnerUp = second->engine;
        verdict.runnerUpScore = second->score;
    }
    if (verdict.engine == "unity")
    {
        verdict.version = UnityVersion(observation.unityHeader);
        const bool il2cpp = Has(observation, Place::eExeDir, "gameassembly.dll") || Has(observation, Place::eModule, "gameassembly.dll")
            || Has(observation, Place::eData, "il2cpp_data\\");
        const bool mono = Has(observation, Place::eData, "managed\\") || Has(observation, Place::eExeDir, "monobleedingedge\\");
        verdict.flavour = il2cpp ? "il2cpp" : mono ? "mono" : "";
        if (!il2cpp && !observation[Place::eManaged].empty())
            verdict.pipeline = Has(observation, Place::eManaged, "unity.renderpipelines.high-definition.runtime.dll")
                    || Has(observation, Place::eManaged, "unity.renderpipelines.highdefinition.runtime.dll") ? "hdrp"
                : Has(observation, Place::eManaged, "unity.renderpipelines.universal.runtime.dll") ? "urp" : "built-in";
    }
    else if (verdict.engine == "unreal")
    {
        verdict.version = UnrealVersion(observation.unrealBranch, &verdict.flavour);
        if (verdict.version.empty() && verdict.flavour.empty())
            verdict.version = UnrealFileVersion(observation.fileVersion, &verdict.flavour);
    }
    return verdict;
}

// Engines SceneFeed has been run on (V1.8 test games: Subnautica and The Forest on Unity, Fallen Order and ARK on
// Unreal Engine 4, Sekiro and Elden Ring on FromSoftware's engine). Everything else is new to it.
inline bool Tested(const Verdict& verdict) noexcept
{
    if (verdict.confidence == Confidence::eNone) return false;
    if (verdict.engine == "unity" || verdict.engine == "fromsoftware") return true;
    return verdict.engine == "unreal" && verdict.flavour == "ue4";
}

// Where the game was bought, from its path and the files the stores leave. `path`: the executable's full path,
// lowercased.
inline const char* Store(std::string_view path, const Observation& observation)
{
    const auto anywhere = [&](std::string_view pattern) {
        for (Place place : {Place::eExeDir, Place::eRoot, Place::eInstall})
            for (const std::string& name : observation[place])
                if (Glob(pattern, name)) return true;
        return false;
    };
    if (path.find("\\steamapps\\common\\") != std::string_view::npos) return "steam";
    if (path.find("\\windowsapps\\") != std::string_view::npos || anywhere("microsoftgame.config")) return "xbox";
    if (anywhere(".egstore\\")) return "epic";
    if (anywhere("goggame-*.info")) return "gog";
    if (path.find("\\ea games\\") != std::string_view::npos) return "ea";
    if (path.find("\\ubisoft game launcher\\") != std::string_view::npos) return "ubisoft";
    return "unknown";
}
}
