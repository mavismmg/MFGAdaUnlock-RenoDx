// strayfg.1: what the files beside a game say about frame generation of its own (scene_feed/game_files.h), on folders laid
// out as in real games. Red Dead Redemption 2 came with a leftover nvngx_dlssg.dll, which switched the scene feed off.
#include "scene_feed/game_files.h"
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

using namespace scene_feed::game_files;
namespace fs = std::filesystem;

namespace {
int failures = 0;
void Check(bool condition, const char* what)
{
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++failures;
}

// A game's folder below the temporary one, removed with this object.
class Game
{
public:
    Game(const wchar_t* name, std::initializer_list<const wchar_t*> files)
        : top_(fs::temp_directory_path() / (L"mfg-game-files-" + std::to_wstring(GetCurrentProcessId())))
        , folder_(top_ / name)
    {
        for (const wchar_t* file : files) {
            const fs::path path = folder_ / file;
            fs::create_directories(path.parent_path());
            std::ofstream(path) << "x";
        }
    }
    ~Game()
    {
        std::error_code ignored;
        fs::remove_all(top_, ignored);
    }
    Game(const Game&) = delete;
    Game& operator=(const Game&) = delete;
    std::wstring operator/(const wchar_t* file) const { return (folder_ / file).wstring(); }

private:
    fs::path top_, folder_;
};

const std::vector<const wchar_t*> kStreamline = { L"sl.interposer.dll" };

// The search over the game's folder. The result's two paths are the caller's and not kept.
Search Look(const std::wstring& executable, const std::wstring& selected, std::vector<const wchar_t*> names = kStreamline)
{
    Search search{executable.c_str(), selected.c_str(), std::move(names)};
    SearchFolder(Root(executable), kGameDepth, search);
    search.executable = search.selected = nullptr;
    return search;
}

void TestRoot()
{
    Check(Root(L"G:\\Red Dead Redemption 2\\RDR2.exe") == L"G:\\Red Dead Redemption 2", "root: the executable's folder");
    Check(Root(L"D:\\Games\\Title\\Title\\Binaries\\Win64\\Title-Win64-Shipping.exe") == L"D:\\Games\\Title\\Title",
        "root: an Unreal project's folder");
    Check(Root(L"D:\\Steam\\steamapps\\common\\Title\\Title.exe") == L"D:\\Steam\\steamapps\\common\\Title",
        "root: never Steam's folder of games");
    Check(Root(L"D:\\Steam\\steamapps\\common\\bin\\Title.exe") == L"D:\\Steam\\steamapps\\common\\bin",
        "root: not even from a game named like a binary folder");
    Check(Root(L"Title.exe").empty(), "root: none without a folder");
}

void TestLeftover()
{
    // The game of the report: its own DLSS, a model somebody copied in, and the mod's and another tool's Streamline.
    const Game game(L"rdr2", { L"RDR2.exe", L"d3d12.dll", L"nvngx_dlss.dll", L"nvngx_dlssg.dll", L"x64\\levels.rpf",
        L"RTXMFG-Streamline\\sl.interposer.dll", L"RTXMFG-Streamline\\nvngx_dlssg.dll", L"OptiScaler\\streamline\\sl.interposer.dll",
        L"OptiScaler\\streamline\\sl.dlss_g.dll" });
    const Search search = Look(game / L"RDR2.exe", game / L"RTXMFG-Streamline");
    Check(search.found.empty(), "leftover: no Streamline of the game's");
    Check(search.model == game / L"nvngx_dlssg.dll", "leftover: the model is seen");
    Check(!search.plugin && search.Complete(), "leftover: no plug-in, and the search is complete");
    const Search dlss = Look(game / L"RDR2.exe", game / L"RTXMFG-Streamline", { L"nvngx_dlss.dll" });
    Check(dlss.found == game / L"nvngx_dlss.dll", "leftover: a search for one file finds it");
}

void TestStreamline()
{
    {
        const Game game(L"streamline", { L"bin\\x64\\Title.exe", L"bin\\x64\\nvngx_dlssg.dll", L"bin\\x64\\sl.dlss_g.dll",
            L"bin\\x64\\sl.interposer.dll" });
        const Search search = Look(game / L"bin\\x64\\Title.exe", L"");
        Check(search.found == game / L"bin\\x64\\sl.interposer.dll", "Streamline: the game's own keeps the feed out");
    }
    {
        // No interposer under its usual name: the plug-in says as much.
        const Game game(L"renamed", { L"Title.exe", L"nvngx_dlssg.dll", L"sl.dlss_g.dll" });
        const Search search = Look(game / L"Title.exe", L"");
        Check(search.found.empty() && !search.model.empty() && search.plugin, "Streamline: the frame generation plug-in is seen");
    }
    {
        // The player's own StreamlinePath: its files are the mod's, whatever the folder's name.
        const Game game(L"private", { L"Title.exe", L"mods\\sl\\sl.interposer.dll", L"mods\\sl\\sl.dlss_g.dll",
            L"mods\\sl\\nvngx_dlssg.dll" });
        const Search search = Look(game / L"Title.exe", game / L"mods\\sl");
        Check(search.found.empty() && search.model.empty() && !search.plugin, "Streamline: the mod's own files do not count");
        const Search other = Look(game / L"Title.exe", game / L"mods");
        Check(!other.found.empty(), "Streamline: files below the mod's folder are the game's");
    }
}

void TestUnreal()
{
    // Streamline among the engine's plug-ins, beside the project's folder.
    const Game game(L"unreal", { L"Title\\Binaries\\Win64\\Title.exe", L"Title\\Binaries\\Win64\\nvngx_dlssg.dll",
        L"Engine\\Plugins\\Marketplace\\nvidia\\Streamline\\Binaries\\ThirdParty\\Win64\\sl.interposer.dll" });
    const std::wstring executable = game / L"Title\\Binaries\\Win64\\Title.exe";
    Search search{executable.c_str(), L"", kStreamline};
    SearchFolder(Root(executable), kGameDepth, search);
    Check(search.found.empty() && !search.model.empty(), "Unreal: the project's folder holds the model alone");
    const std::wstring engine = EngineBeside(Root(executable));
    Check(engine == game / L"Engine", "Unreal: the engine's folder beside it");
    SearchFolder(engine, kEngineDepth, search);
    Check(!search.found.empty(), "Unreal: Streamline among the engine's plug-ins");
    Check(EngineBeside(game / L"Engine\\Plugins").empty(), "Unreal: no engine's folder where there is none");
}

void TestGameAsks()
{
    const HMODULE own = GetModuleHandleW(nullptr);
    wchar_t path[2048]{};
    GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
    const std::wstring root = Root(path);
    // Put together here, so that the whole of it stands nowhere in this executable's image.
    std::string absent = "DLSSG.";
    absent += "NoSuchInput";
    // This test holds kModelInput itself, as a game that asks NGX for frame generation would.
    Check(ImageHolds(own, kModelInput), "asks: the name of the input is found in an image");
    Check(!ImageHolds(own, absent.c_str()), "asks: a name that is not there is not found");
    Check(!ImageHolds(nullptr, kModelInput), "asks: no image, nothing found");
    Check(!ImageHolds(GetModuleHandleW(L"kernel32.dll"), kModelInput), "asks: not in one of Windows' own");
    std::vector<HMODULE> checked;
    Check(GameAsksForFrames(root, nullptr, checked), "asks: a game that names the input");
    Check(checked.empty(), "asks: that module is asked again");
    Check(!GameAsksForFrames(root, own, checked), "asks: the mod's own module does not count");
    checked.clear();
    Check(!GameAsksForFrames(root, nullptr, checked, absent.c_str()), "asks: a game that does not");
    Check(std::find(checked.begin(), checked.end(), own) != checked.end(), "asks: its executable was read");
    Check(!GameAsksForFrames(root, nullptr, checked), "asks: and is not read again");
    checked.clear();
    Check(GameAsksForFrames(L"", nullptr, checked), "asks: a game of unknown folder may");
}

void TestShownPath()
{
    Check(ShownPath(L"G:\\Game\\bin\\sl.interposer.dll", L"G:\\Game") == "bin\\sl.interposer.dll", "shown: from the game's folder");
    Check(ShownPath(L"G:\\Game2\\sl.interposer.dll", L"G:\\Game") == "sl.interposer.dll", "shown: the name alone outside it");
    Check(ShownPath(L"G:\\Game\\\x00FC\\a.dll", L"G:\\Game") == "\xC3\xBC\\a.dll", "shown: in UTF-8");
    Check(ShownPath(L"", L"G:\\Game").empty(), "shown: nothing for nothing");
}
}

int main()
{
    TestRoot();
    TestLeftover();
    TestStreamline();
    TestUnreal();
    TestGameAsks();
    TestShownPath();
    std::printf("%d failures\n", failures);
    return failures ? 1 : 0;
}
