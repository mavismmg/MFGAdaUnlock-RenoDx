// indiefix.2: the search for Unreal Engine's console variables, run for real against objects of this test's own, laid out as
// the engine lays them out: the map's entries and the objects on the heap, the game's TAutoConsoleVariable records in the
// module's data. No game is needed.
#include "scene_feed/unreal_cvars.cpp"
#include <memory>

namespace single_module { void Log(const wchar_t* text) noexcept { std::printf("%ls\n", text); } }

namespace
{
using namespace scene_feed::unreal_cvars;
#define CHECK(expr) do { if (!(expr)) { std::printf("line %d: %s\n", __LINE__, #expr); return false; } } while (0)

struct Record { const void* vtable = nullptr; void* object = nullptr; void* value = nullptr; };
// As the game's statics: written before the search, in this module's data. One of FAutoConsoleVariableRef's kind (no value,
// the next static's vtable after the object) stands before each.
struct Statics { Record reference, own; };
Statics gStatics[3];
const int gVtable = 0;   // any address in this module

struct Entry { wchar_t* name; int32_t length, capacity; void* object; int32_t next[2]; };

struct Engine
{
    static constexpr size_t kBytes = 1024;
    std::unique_ptr<uint8_t[]> memory[3];
    uint8_t* objects[3]{};
    std::unique_ptr<wchar_t[]> names[3], help;
    std::unique_ptr<Entry[]> map{new Entry[3]{}};
    size_t offset = 0;

    // `shift`: where the objects lie in a cache line, so that a pair can be made to lie in two.
    Engine(size_t at, float percent, bool records, size_t shift = 0) : offset(at)
    {
        help.reset(new wchar_t[8]{L"percent"});
        const int32_t length = 8;
        for (size_t index = 0; index < 3; ++index)
        {
            const size_t characters = std::wcslen(gVariables[index].name) + 1;
            names[index].reset(new wchar_t[characters]);
            std::memcpy(names[index].get(), gVariables[index].name, characters * sizeof(wchar_t));
            memory[index].reset(new uint8_t[kBytes]{});
            uint8_t* const object = reinterpret_cast<uint8_t*>((reinterpret_cast<uintptr_t>(memory[index].get()) + 63) & ~uintptr_t(63)) + shift;
            objects[index] = object;
            const void* const vtable = &gVtable;
            const wchar_t* const text = help.get();
            std::memcpy(object, &vtable, 8);
            std::memcpy(object + 8, &text, 8);
            std::memcpy(object + 16, &length, 4);
            std::memcpy(object + 20, &length, 4);
            const int32_t value = index == 1 ? 1 : 0;
            Set(index, index == 0 ? Bits(percent) : uint32_t(value));
            map[index] = {names[index].get(), int32_t(characters), int32_t(characters), object, {-1, -1}};
            gStatics[index] = {};
            if (records) gStatics[index] = {{&gVtable, object, nullptr}, {&gVtable, object, object + offset}};
        }
    }
    // Nothing of this engine is left for the next search to find in freed memory.
    ~Engine()
    {
        for (Statics& statics : gStatics) statics = {};
        for (size_t index = 0; index < 3; ++index)
        {
            SecureZeroMemory(memory[index].get(), kBytes);
            SecureZeroMemory(names[index].get(), size_t(map[index].length) * sizeof(wchar_t));
        }
        SecureZeroMemory(map.get(), 3 * sizeof(Entry));
    }
    static uint32_t Bits(float value) { uint32_t bits = 0; std::memcpy(&bits, &value, 4); return bits; }
    void Set(size_t index, uint32_t bits)
    {
        std::memcpy(objects[index] + offset, &bits, 4);
        std::memcpy(objects[index] + offset + 4, &bits, 4);
    }
    uint32_t Get(size_t index, size_t at) const
    {
        uint32_t bits = 0;
        std::memcpy(&bits, objects[index] + at, 4);
        return bits;
    }
    float Percent() const { const uint32_t bits = Get(0, offset); float value = 0; std::memcpy(&value, &bits, 4); return value; }
};

// The search runs once in a game's process; here once for each engine.
Status Searched()
{
    gState = kNotAsked;
    gWhy = "";
    gAppliedMs = 0;
    gOn = false;
    gLastPercent = 0.0f;
    gPeekObject = 0;
    for (Variable& variable : gVariables) {
        const Variable fresh{variable.name, variable.isFloat};
        variable = fresh;
    }
    Find();
    for (int wait = 0; wait < 3000 && Snapshot().searching; ++wait) Sleep(10);
    return Snapshot();
}

bool Unreal5(size_t shift)
{
    // MISERY: r.ScreenPercentage is 0, "the project's default", and 1.0 stands twice elsewhere in its object.
    Engine engine(236, 0.0f, true, shift);
    const float one = 1.0f;
    std::memcpy(engine.objects[0] + 176, &one, 4);
    std::memcpy(engine.objects[0] + 180, &one, 4);
    const Status status = Searched();
    CHECK(status.found && status.exact && status.screenPercentage == 0.0f);
    Want(true, 66.667f);
    CHECK(engine.Percent() == 66.667f && engine.Get(0, 176) == Engine::Bits(1.0f) && engine.Get(0, 180) == Engine::Bits(1.0f));
    CHECK(engine.Get(1, 236) == 1 && engine.Get(2, 236) == 1 && engine.Get(2, 240) == 1);
    CHECK(Snapshot().on && Snapshot().found);
    Want(false, 100.0f);
    CHECK(engine.Percent() == 0.0f && engine.Get(1, 236) == 1 && engine.Get(2, 236) == 0 && !Snapshot().on);
    // The record names another object now: nothing is written.
    gStatics[0].own.object = engine.objects[1];
    Want(true, 50.0f);
    CHECK(engine.Percent() == 0.0f && !Snapshot().on && !Snapshot().found);
    return true;
}

bool Unreal4()
{
    Engine engine(72, 100.0f, true);
    const Status status = Searched();
    CHECK(status.found && status.exact && status.screenPercentage == 100.0f);
    Want(true, 50.0f);
    CHECK(engine.Percent() == 50.0f);
    Want(false, 100.0f);
    CHECK(engine.Percent() == 100.0f);
    return true;
}

// Without records the value itself has to show the place, as before; 1.0 no longer passes for a percentage.
bool Guessed4()
{
    {
        Engine engine(72, 77.0f, false);
        const Status status = Searched();
        CHECK(status.found && !status.exact && status.screenPercentage == 77.0f);
    }
    Engine engine(236, 0.0f, false);
    const float one = 1.0f;
    std::memcpy(engine.objects[0] + 176, &one, 4);
    std::memcpy(engine.objects[0] + 180, &one, 4);
    const Status status = Searched();
    CHECK(!status.found && !std::strcmp(status.why, "no_screen_percentage_value"));
    Want(true, 50.0f);
    CHECK(engine.Get(0, 176) == Engine::Bits(1.0f) && engine.Percent() == 0.0f);
    return true;
}

// Two records that disagree are no answer.
bool Disagreeing()
{
    Engine engine(72, 0.0f, true);
    gStatics[2].reference = {&gVtable, engine.objects[0], engine.objects[0] + 96};
    CHECK(!Searched().found);
    return true;
}
}

int main()
{
    // The pair at +236 within one cache line, then over two (16 + 236 = 3 * 64 + 60).
    if (!Unreal5(0) || !Unreal5(16) || !Unreal4() || !Guessed4() || !Disagreeing()) return 1;
    std::puts("Unreal console variables: found through the game's records, set, put back and refused");
    return 0;
}
