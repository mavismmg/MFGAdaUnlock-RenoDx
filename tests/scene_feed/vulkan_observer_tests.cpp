// V1.8.1: when the Vulkan observer copies the scene's depth (source/native/scene_feed/vulkan_observer_policy.h).
// Built /W4 /WX, C++20, with source/native on the include path; no Vulkan. Exit code 0 when everything passed.
#include "scene_feed/vulkan_observer_policy.h"
#include <cstdio>

using namespace scene_feed::vulkan_observer;

namespace
{
int gFailures = 0;
#define CHECK(condition) do { if (!(condition)) { std::printf("FAILED line %d: %s\n", __LINE__, #condition); ++gFailures; } } while (false)

// One frame's passes over the image after its clear: the draws of each. Returns the pass after which the last copy was
// made (0: none), and how many were.
struct Copies { uint32_t last = 0, count = 0, draws = 0; };
Copies Frame(CopyPlan& plan, std::initializer_list<uint32_t> passes, bool clear = true)
{
    if (clear) plan.Clear();
    Copies out;
    uint32_t index = 0;
    for (const uint32_t draws : passes) {
        ++index;
        if (plan.End(draws)) out = {index, out.count + 1, plan.Draws()};
    }
    plan.Present();
    return out;
}

void TestFormats()
{
    CHECK(DepthFormat(124) && DepthFormat(125) && DepthFormat(126) && DepthFormat(129) && DepthFormat(130));
    CHECK(!DepthFormat(127) && !DepthFormat(100) && !DepthFormat(131));
    CHECK(!StencilToo(126) && StencilToo(128) && StencilToo(129) && StencilToo(130));
    CHECK(VelocityRank(83) > VelocityRank(103) && VelocityRank(103) && !VelocityRank(97));
    CHECK(DepthHalfLayout(1000241000) && !DepthHalfLayout(3));
}
void TestOnePass()
{
    CopyPlan plan;
    for (int frame = 0; frame < 5; ++frame) {
        const Copies made = Frame(plan, {200});
        CHECK(made.count == 1 && made.last == 1 && made.draws == 200);
    }
}
void TestManyPasses()
{
    // DXVK ends its pass at every barrier: the depth is whole only after the last.
    CopyPlan plan;
    const Copies first = Frame(plan, {20, 100, 60, 30, 5, 5});
    CHECK(first.count >= 1 && first.count <= CopyPlan::kMostCopies);
    for (int frame = 0; frame < 5; ++frame) {
        const Copies made = Frame(plan, {20, 100, 60, 30, 5, 5});
        CHECK(made.last == 6 && made.draws == 220 && made.count <= 2);
    }
    CHECK(plan.Expected() == 0 || plan.Expected() == 6);
    // A pass fewer: the copy made when nearly everything was drawn stands in, and the next frame knows better.
    const Copies shorter = Frame(plan, {20, 100, 60, 30, 5});
    CHECK(shorter.count == 1 && shorter.draws >= 198);
    CHECK(Frame(plan, {20, 100, 60, 30, 5}).last == 5);
    // Passes more than known, each with a good deal behind it.
    const Copies longer = Frame(plan, {20, 100, 60, 30, 5, 80});
    CHECK(longer.last == 6 && longer.draws == 295);
}
void TestSecondRun()
{
    // The scene, then a weapon over a cleared depth: the scene's run is the one that counts.
    CopyPlan plan;
    for (int frame = 0; frame < 4; ++frame) {
        const Copies scene = Frame(plan, {300, 100});
        plan.Clear();
        CHECK(!plan.End(5) || plan.Draws() < 400);
        plan.Present();
        CHECK(scene.count >= 1);
        if (frame) CHECK(scene.last == 2 && scene.draws == 400);
    }
    // Fewer draws than any scene has: a menu. Nothing is copied.
    CHECK(Frame(plan, {4, 3}).count == 0);
    // The scene itself became small and stays so: it is learned again.
    for (uint32_t frame = 0; frame < CopyPlan::kSmallerRuns + 2; ++frame) Frame(plan, {20, 10, 10});
    CHECK(Frame(plan, {20, 10, 10}).last == 3);
}
void TestTurns()
{
    using Use = scene_feed::live_policy::DepthUse;
    TargetsInTurn turns;
    // One target, and a second drawn into in every frame: no turns.
    for (int i = 0; i < 40; ++i) { const Use uses[] = {{1, 500}, {2, uint32_t(i % 2 ? 600 : 400)}}; turns.Update(uses, 2, 1); CHECK(!turns.Count()); }
    // In turns, with a few draws into the one that rests and part of the next frame counted already.
    for (int i = 0; i < 40; ++i) {
        const Use uses[] = {{uint64_t(1 + i % 2), 1100}, {uint64_t(2 - i % 2), uint32_t(i % 3 ? 11 : 200)}};
        turns.Update(uses, 2, 1);
        if (i > 20) CHECK(turns.Count() == 2 && turns.Has(1) && turns.Has(2) && !turns.Has(3) && !turns.Has(0) && turns.Name() == 1);
    }
    // One of them stays: over, within a few frames.
    for (int i = 0; i < 20; ++i) { const Use uses[] = {{2, 1100}}; turns.Update(uses, 1, 2); }
    CHECK(!turns.Count() && !turns.Name());
    // The scene moves once: no turns.
    for (int i = 0; i < 40; ++i) { const Use uses[] = {{uint64_t(i < 20 ? 2 : 3), 900}}; turns.Update(uses, 1, 2); CHECK(!turns.Count()); }
}
void TestNeverCleared()
{
    // A run starts with the present where the game clears nothing.
    CopyPlan plan;
    for (int frame = 0; frame < 4; ++frame) {
        const Copies made = Frame(plan, {50, 50}, false);
        CHECK(made.count >= 1 && made.draws <= 100);
        if (frame) CHECK(made.last == 2 && made.draws == 100);
    }
    CopyPlan vectors(1);
    CHECK(Frame(vectors, {1}, false).count == 1);
    // A suspended pass counts, and nothing is recorded after it.
    CopyPlan suspended;
    suspended.Clear();
    suspended.Add(40);
    CHECK(suspended.End(1) && suspended.Draws() == 41);
    CHECK(!suspended.End(0));
}
void TestJitter()
{
    CHECK(!JitterOf(0).x && !JitterOf(0).y);
    for (uint32_t step = 1; step <= kJitterSteps; ++step) {
        const auto offset = JitterOf(step);
        CHECK((offset.x || offset.y) && std::fabs(offset.x) < 0.5f && std::fabs(offset.y) < 0.5f);
    }
    // The scene's draws: compared with the depth, by the pipeline or by what was set last.
    CHECK(ComparesDepth(eDepthTest, false, true) && !ComparesDepth(0, true, false) && !ComparesDepth(eDepthTest | eAnyDepth, true, false));
    CHECK(ComparesDepth(eDynamicTest, true, false) && !ComparesDepth(eDynamicTest | eDepthTest, false, false));
    CHECK(!ComparesDepth(eDepthTest | eDynamicCompare, true, true) && ComparesDepth(eDepthTest | eDynamicCompare | eAnyDepth, true, false));
    // Y up as Vulkan writes it, DXVK's half a pixel, and what is not the whole target.
    CHECK(CoversTarget(0, 0, 1280, 720, 1280, 720) && CoversTarget(0.5f, 720.5f, 1280, -720, 1280, 720));
    CHECK(!CoversTarget(0, 0, 640, 720, 1280, 720) && !CoversTarget(640, 720, 1280, -720, 1280, 720) && !CoversTarget(0, 720, 1280, 720, 1280, 720));
    JitterUse use;
    use.Add(0, 3, 2);
    CHECK(!use.Mixed() && !use.step);
    use.Add(100, 0, 2);
    CHECK(!use.Mixed() && use.step == 2);
    use.Add(0, 60, 2);
    CHECK(use.Mixed());
    use = {};
    use.Add(100, 0, 2);
    use.Add(1, 0, 3);
    CHECK(use.Mixed());
    // One step a frame, by the pass into the window's image: a second run of the scene's depth keeps the offset.
    FrameStep step;
    CHECK(step.Take() && !step.Take());
    for (int frame = 0; frame < 20; ++frame) { step.Back(); step.Back(); step.Present(); CHECK(step.Take() && !step.Take()); }
    // Presents of frames recorded before do not start one in the middle; without such a pass they do.
    for (int present = 0; present < 3; ++present) step.Present();
    CHECK(!step.Take());
    for (uint32_t present = 0; present <= FrameStep::kWithout; ++present) step.Present();
    CHECK(step.Take() && !step.Take());
    step.Present();
    CHECK(step.Take());
}
}

int main()
{
    TestFormats();
    TestOnePass();
    TestManyPasses();
    TestSecondRun();
    TestNeverCleared();
    TestTurns();
    TestJitter();
    if (gFailures) { std::printf("%d check(s) failed\n", gFailures); return 1; }
    std::printf("vulkan observer: all checks passed\n");
    return 0;
}
