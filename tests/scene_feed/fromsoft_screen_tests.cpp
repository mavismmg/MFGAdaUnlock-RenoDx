// fromsoftres.5: FromSoftware's engine route (scene_feed/fromsoft_screen.cpp) against a stand-in for the engine in this
// process, built from what Elden Ring 2.7.2.0's code does: the window object with the engine's class name, its current
// and wanted screen settings, its size lists; an update that applies the wanted settings where they differ, and buffers
// that follow only the window's WM_SIZE, which the chain's proxy sends where the display keeps its size (SizeNotice).
#include "scene_feed/closing_window.h"
#include "scene_feed/fromsoft_screen.h"
#include "scene_feed/live_policy.h"
#include "single_module.h"
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <vector>

namespace single_module {
void Log(const wchar_t* text) noexcept { std::wprintf(L"  %ls\n", text); }
}

unsigned checks = 0, failures = 0;
void Check(bool ok, const char* text)
{ ++checks; failures += !ok; std::cout << (ok ? "PASS " : "FAIL ") << text << '\n' << std::flush; }

// fromsoftres.7: the window of a game that is closing (scene_feed/closing_window.h), with real windows off the screen.
unsigned gSizes = 0, gShows = 0;
LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wide, LPARAM low)
{
    gSizes += message == WM_SIZE;
    gShows += message == WM_SHOWWINDOW;
    return DefWindowProcW(window, message, wide, low);
}
HWND MakeWindow(DWORD style, HWND parent = nullptr)
{
    const HWND window = CreateWindowExW(parent ? 0 : WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"FromSoftClosing", L"", style,
        parent ? 0 : -4000, parent ? 0 : -4000, 64, 64, parent, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (window) ShowWindow(window, SW_SHOWNA);
    return window;
}
void ClosingWindowTests()
{
    namespace closing = scene_feed::closing_window;
    WNDCLASSW type{};
    type.lpfnWndProc = &WindowProc;
    type.hInstance = GetModuleHandleW(nullptr);
    type.lpszClassName = L"FromSoftClosing";
    RegisterClassW(&type);
    const HWND game = MakeWindow(WS_POPUP), other = MakeWindow(WS_POPUP), child = MakeWindow(WS_CHILD, other);
    Check(game && other && child && IsWindowVisible(game) && IsWindowVisible(child), "the closing game's windows are on the desktop");

    Check(!closing::ShowAgain(game), "a window nobody hid is not shown again");
    gSizes = gShows = 0;
    Check(closing::Hide(game) && !IsWindowVisible(game), "the window is hidden when its game lets go of its chain");
    Check(gShows == 1 && gSizes == 0, "without a WM_SIZE, which the engine would take for a resize");
    Check(!closing::ShowAgain(other) && !IsWindowVisible(game), "a chain for another window leaves it hidden");
    Check(closing::ShowAgain(game) && IsWindowVisible(game), "a new chain for it brings it back");
    Check(!closing::ShowAgain(game), "once");

    ShowWindow(game, SW_HIDE);   // the engine's own answer to WM_CLOSE
    Check(!closing::Hide(game) && !closing::ShowAgain(game) && !IsWindowVisible(game), "a window its game hid stays the game's business");
    Check(!closing::Hide(child) && IsWindowVisible(child), "a child window stays");
    DestroyWindow(game);
    Check(!closing::Hide(game) && !closing::Hide(nullptr) && !closing::ShowAgain(nullptr), "no window, nothing to hide");

    struct Foreign { HWND window = nullptr; HANDLE made = nullptr, end = nullptr; } foreign;
    foreign.made = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    foreign.end = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const HANDLE thread = CreateThread(nullptr, 0, [](void* raw) -> DWORD {   // owns a window and answers no messages
        auto& self = *static_cast<Foreign*>(raw);
        self.window = MakeWindow(WS_POPUP);
        SetEvent(self.made);
        WaitForSingleObject(self.end, 20000);
        if (self.window) DestroyWindow(self.window);
        return 0;
    }, &foreign, 0, nullptr);
    if (thread) WaitForSingleObject(foreign.made, 10000);
    const ULONGLONG start = GetTickCount64();
    Check(foreign.window && !closing::Hide(foreign.window) && IsWindowVisible(foreign.window),
        "a window of a thread that answers no messages stays");
    closing::gHidden.store(foreign.window);
    Check(closing::ShowAgain(foreign.window), "one hidden before is asked back");
    Check(GetTickCount64() - start < 2000, "and neither waits for that thread");
    SetEvent(foreign.end);
    if (thread) { WaitForSingleObject(thread, 10000); CloseHandle(thread); }
    CloseHandle(foreign.made);
    CloseHandle(foreign.end);
    DestroyWindow(other);
}

// The engine's class by name (its RTTI is how the route finds it) and an object as large as the part the route reads.
namespace CS {
class CSWindowImp
{
public:
    virtual ~CSWindowImp() = default;
    uint8_t rest[0x400 - 8]{};
};
}
CS::CSWindowImp* gWindowObject = nullptr;   // the engine's singleton pointer, in this executable's writable data

namespace screen = scene_feed::fromsoft_screen;
constexpr size_t kCurrent = 0x6C, kWanted = 0xD0, kLists = 0x140;
constexpr int32_t kFullScreen = 1;

struct Size
{
    int32_t width = 0, height = 0;
    bool operator==(const Size&) const = default;
};
constexpr Size k4K{3840, 2160}, k1440{2560, 1440}, k1080{1920, 1080}, k720{1280, 720};

struct ListObject { uint64_t head = 0, begin = 0, end = 0, capacity = 0, spare[2]{}; };
static_assert(sizeof(ListObject) == 0x30);

struct Engine
{
    Size buffers = k4K;
    bool noted = false;       // WM_SIZE seen, the buffers follow at the next update that changes nothing
    bool deaf = false;        // the message does not arrive
    uint32_t applied = 0;
    scene_feed::live_policy::SizeNotice notice;
    std::vector<int32_t> entries;
    ListObject lists[3];

    uint8_t* Object() { return reinterpret_cast<uint8_t*>(gWindowObject); }
    Size Pair(size_t block)
    {
        Size size;
        std::memcpy(&size, Object() + block + kFullScreen * 8, sizeof(size));
        return size;
    }
    void Choose(Size size) { std::memcpy(Object() + kWanted + kFullScreen * 8, &size, sizeof(size)); }

    void Build()
    {
        gWindowObject = new CS::CSWindowImp;
        const int32_t settings[7] = {2560, 1440, 3840, 2160, 3840, 2160, kFullScreen};
        std::memcpy(Object() + kCurrent, settings, sizeof(settings));
        std::memcpy(Object() + kWanted, settings, sizeof(settings));
        for (const Size size : {k720, k1080, k1440, k4K})
            for (const int32_t value : {size.width, size.height, 120, 1}) entries.push_back(value);
        for (size_t mode = 0; mode < 3; ++mode) {
            lists[mode].begin = reinterpret_cast<uint64_t>(entries.data());
            lists[mode].end = lists[mode].capacity = lists[mode].begin + entries.size() * sizeof(int32_t);
            const uint64_t pointer = reinterpret_cast<uint64_t>(&lists[mode]);
            std::memcpy(Object() + kLists + mode * 8, &pointer, sizeof(pointer));
        }
    }
    // The engine's update (0x140E93D80): ResizeTarget through the proxy, whose display stays at 3840x2160.
    void Update()
    {
        if (!(Pair(kCurrent) == Pair(kWanted))) {
            std::memcpy(Object() + kCurrent, Object() + kWanted, 0x64);
            ++applied;
            const Size asked = Pair(kCurrent);
            if (notice.Due(uint32_t(asked.width), uint32_t(asked.height), uint32_t(buffers.width), uint32_t(buffers.height), false,
                    GetTickCount64()) && !deaf)
                noted = true;
        } else if (noted) {
            noted = false;
            buffers = Pair(kCurrent);
            notice.Followed(uint32_t(buffers.width), uint32_t(buffers.height));
        }
    }
    bool Askable()
    {
        const char* why = "";
        return screen::Askable(uint32_t(buffers.width), uint32_t(buffers.height), why);
    }
    bool Ask(Size size)
    {
        const char* why = "";
        return screen::Ask(uint32_t(buffers.width), uint32_t(buffers.height), uint32_t(size.width), uint32_t(size.height), why);
    }
    // Frames until both structs hold `settings` with the buffers at `picture`, or `ms` are over; askable all along.
    bool Until(Size settings, Size picture, ULONGLONG ms, bool& askable)
    {
        const ULONGLONG end = GetTickCount64() + ms;
        do {
            Update();
            askable = Askable() && askable;
            if (buffers == picture && Pair(kCurrent) == settings && Pair(kWanted) == settings && !noted) return true;
            Sleep(8);
        } while (GetTickCount64() < end);
        return false;
    }
};

int main()
{
    ClosingWindowTests();
    static Engine engine;
    engine.Build();
    bool askable = true;
    Check(screen::Detect() && engine.Askable(), "the engine is found by its class and its settings");
    uint32_t pairs[32]{};
    Check(screen::ListedSizes(pairs, 16) == 4, "its size list is read");

    Check(engine.Ask(k720) && engine.Pair(kWanted) == k720 && engine.Pair(kCurrent) == k4K, "an ask goes into the wanted settings");
    engine.Update();
    engine.Update();
    Check(engine.buffers == k720, "told of the size, the engine renders 1280x720");
    Check(engine.Until(k4K, k720, 2500, askable) && askable,
        "then its settings hold the player's 3840x2160 again, which is what it saves, and it goes on at 1280x720");
    const uint32_t applied = engine.applied;
    for (int frame = 0; frame < 50; ++frame) engine.Update();
    Check(engine.applied == applied && engine.buffers == k720 && engine.Askable(), "equal settings change nothing in the engine");

    Check(engine.Ask(k1440) && engine.Until(k4K, k1440, 2500, askable), "another mode is asked from there");
    Check(engine.Ask(k4K) && engine.Until(k4K, k4K, 1000, askable), "DLAA brings the player's resolution back, though the settings held it already");
    Check(!screen::TakeReturned(), "that is no return of the engine's own");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 again");
    screen::GiveBack(uint32_t(engine.buffers.width), uint32_t(engine.buffers.height));
    Check(engine.Until(k4K, k4K, 1000, askable), "with no DLSS mode left the game is given the player's resolution back");
    const uint32_t given = engine.applied;
    screen::GiveBack(uint32_t(engine.buffers.width), uint32_t(engine.buffers.height));
    engine.Update();
    Check(engine.applied == given, "once");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 a third time");
    engine.buffers = k4K;   // the window left and taken again: the engine resizes to its settings
    Check(engine.Askable() && !screen::TakeReturned(), "a return within seconds counts as the game's");

    Check(engine.Ask(k720) && engine.Until(k4K, k720, 2500, askable), "asked for 1280x720 a fourth time");
    engine.Choose(k1080);   // the player picks 1920x1080 in the game's options
    bool meanwhile = true;   // for a frame the settings hold neither the game's size nor one the route knows
    Check(engine.Until(k1080, k1080, 1000, meanwhile), "the player's new choice is applied");
    const ULONGLONG look = GetTickCount64() + 2000;
    while (!engine.Askable() && GetTickCount64() < look) Sleep(20);
    Check(engine.Askable(), "and the settings are found again with it");
    Check(engine.Ask(k720) && engine.Until(k1080, k720, 2500, askable), "and is the one put back after the next ask");
    Check(engine.Ask(k1080) && engine.Until(k1080, k1080, 1000, askable), "and the one DLAA goes to");

    engine.deaf = true;
    Check(engine.Ask(k720) && engine.Until(k1080, k1080, 4500, askable) && engine.applied > given,
        "an engine whose buffers do not follow keeps the player's resolution in its settings");
    Check(askable, "but for the player's own change, the engine could be asked on every frame");

    std::cout << (failures ? "FROMSOFT_SCREEN_TESTS_FAIL " : "FROMSOFT_SCREEN_TESTS_PASS ") << checks - failures << '/' << checks << '\n';
    return failures ? 1 : 0;
}
