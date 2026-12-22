// Run the shipping main-thread display code against small Mono and IL2CPP metadata tables.
// No managed assemblies, game, hooks or GPU are needed.
#include "scene_feed/unity_screen.cpp"

namespace single_module { void Log(const wchar_t*) noexcept {} }

// Mono's handle calls as Unity 2022 and 6 export them: both kinds side by side (MonoHandles).
extern "C"
{
__declspec(dllexport) uint32_t mono_gchandle_new(void*, int) { return 1; }
__declspec(dllexport) void* mono_gchandle_get_target(uint32_t) { return nullptr; }
__declspec(dllexport) void mono_gchandle_free(uint32_t) {}
__declspec(dllexport) void* mono_gchandle_new_v2(void* object, int) { return object; }
__declspec(dllexport) void* mono_gchandle_get_target_v2(void* handle) { return handle; }
__declspec(dllexport) void mono_gchandle_free_v2(void*) {}
}

namespace
{
using namespace scene_feed::unity_screen;
// The high half of an address, as Unity 6's garbage-collector handles have one.
constexpr GcHandle kHandle = 0x00007ff600000000ull;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return false; } } while (0)

struct Method
{
    const char* name;
    int result;
    uint32_t count = 0;
    int args[3]{};
};
struct Type { Method* methods; size_t count; };
struct Asset { Type* type; float scale; };
Method screenMethods[] = {{"get_width",8},{"get_height",8},{"get_fullScreenMode",0x11},{"SetResolution",1,3,{8,8,0x11}}};
Method pipelineMethods[] = {{"get_currentRenderPipeline",0x12}};
Method scaleMethods[] = {{"get_renderScale",12},{"set_renderScale",1,1,{12}}};
Type screen{screenMethods,std::size(screenMethods)}, settings{pipelineMethods,1}, urp{scaleMethods,2}, other{};
Method cameraMethods[] = {
    {"get_main",0x12}, {"get_allCameras",0x1d}, {"get_cameraType",0x11}, {"get_targetDisplay",8},
    {"get_targetTexture",0x12}, {"get_orthographic",2}, {"get_stereoEnabled",2}, {"get_pixelWidth",8},
    {"get_pixelHeight",8}, {"get_depthTextureMode",0x11}, {"set_depthTextureMode",1,1,{0x11}},
    {"AddCommandBuffer",1,2,{0x11,0x12}}, {"RemoveCommandBuffer",1,2,{0x11,0x12}}
};
Method behaviourMethods[] = {{"get_isActiveAndEnabled",2}};
Type cameraType{cameraMethods,std::size(cameraMethods)}, behaviourType{behaviourMethods,1}, arrayType{};
struct Camera
{
    bool enabled = true, ortho = false, stereo = false;
    int kind = 1, display = 0, width = 3840, height = 2160, depth = 1;
    void* texture = nullptr;
    bool attached = false;
};
struct Fixture
{
    Camera* tagged = nullptr;
    Camera* cameras[3]{};
    uintptr_t count = 0;
    bool pinned = false, invalidArray = false, failRead = false;
    void* eventCamera = nullptr;
    Asset* active = nullptr;
    void* held = nullptr;
    int width = 3840, height = 2160, mode = 1;
    int pendingWidth = 0, pendingHeight = 0;
    int screenWrites = 0, scaleWrites = 0;
    bool clamp = false, refuse = false;
} game;

void* Invoke(void* method, void* object, void** args, void** exception)
{
    if (method == &cameraMethods[0]) return game.tagged;
    if (method == &cameraMethods[1]) return game.cameras;
    auto* cam = static_cast<Camera*>(object);
    if (method == &behaviourMethods[0]) return &cam->enabled;
    if (method == &cameraMethods[2]) return &cam->kind;
    if (method == &cameraMethods[3]) return &cam->display;
    if (method == &cameraMethods[4]) {
        if (game.failRead) *exception = method;
        return cam->texture;
    }
    if (method == &cameraMethods[5]) return &cam->ortho;
    if (method == &cameraMethods[6]) return &cam->stereo;
    if (method == &cameraMethods[7]) return &cam->width;
    if (method == &cameraMethods[8]) return &cam->height;
    if (method == &cameraMethods[9]) return &cam->depth;
    if (method == &cameraMethods[10]) { cam->depth = *static_cast<int*>(args[0]); return nullptr; }
    if (method == &cameraMethods[11] || method == &cameraMethods[12]) {
        cam->attached = method == &cameraMethods[11];
        return nullptr;
    }
    if (method == &pipelineMethods[0]) return game.active;
    if (method == &screenMethods[0]) return &game.width;
    if (method == &screenMethods[1]) return &game.height;
    if (method == &screenMethods[2]) return &game.mode;
    if (method == &screenMethods[3]) {
        ++game.screenWrites;
        game.pendingWidth = *static_cast<int*>(args[0]);
        game.pendingHeight = *static_cast<int*>(args[1]);
        return nullptr;
    }
    auto* asset = static_cast<Asset*>(object);
    if (asset && asset->type == &urp) {
        if (method == &scaleMethods[0]) return &asset->scale;
        if (method == &scaleMethods[1] && !game.refuse) {
            const float value = *static_cast<float*>(args[0]);
            asset->scale = game.clamp && value < 0.6f ? 0.6f : value;
            ++game.scaleWrites;
            return nullptr;
        }
    }
    *exception = method;
    return nullptr;
}

Api Fake(Runtime runtime)
{
    Api api;
    api.domain = &game;
    api.runtime = runtime;
    api.classFromName = [](void* image, const char* ns, const char* name) -> void* {
        if (image == &urp && !strcmp(ns, "UnityEngine.Rendering.Universal") && !strcmp(name,"UniversalRenderPipelineAsset"))
            return &urp;
        if (image == &screen && !strcmp(name,"Screen")) return &screen;
        if (image == &screen && !strcmp(name,"GraphicsSettings")) return &settings;
        if (image == &screen && !strcmp(name,"Camera")) return &cameraType;
        if (image == &screen && !strcmp(name,"Behaviour")) return &behaviourType;
        return nullptr;
    };
    api.classMethods = [](void* type, void** it) -> void* {
        auto* t = static_cast<Type*>(type);
        auto* m = *it ? static_cast<Method*>(*it) : t->methods;
        if (!m || m == t->methods + t->count) return nullptr;
        *it = m + 1;
        return m;
    };
    api.objectClass = [](void* obj) -> void* {
        if (obj == game.cameras) return game.invalidArray ? &other : &arrayType;
        for (auto* cam : game.cameras) if (cam == obj) return &cameraType;
        return static_cast<Asset*>(obj)->type;
    };
    api.arrayClass = [](void* type, uint32_t rank) -> void* { return type == &cameraType && rank == 1 ? &arrayType : nullptr; };
    api.arrayLength = [](void*) { return game.count; };
    api.arrayAddr = [](void*, int bytes, uintptr_t i) -> char* {
        if (!game.pinned || bytes != int(sizeof(void*)) || i >= std::size(game.cameras)) return nullptr;
        return reinterpret_cast<char*>(&game.cameras[i]);
    };
    api.methodName = [](void* m) { return static_cast<Method*>(m)->name; };
    api.methodFlags = [](void*, uint32_t*) -> uint32_t { return 6; };
    api.unbox = api.monoSignature = [](void* obj) { return obj; };
    api.typeCode = [](void* t) { return *static_cast<int*>(t); };
    api.returnType = [](void* m) -> void* { return &static_cast<Method*>(m)->result; };
    api.monoParamCount = api.il2cppParamCount = [](void* m) { return static_cast<Method*>(m)->count; };
    api.monoParams = [](void* m, void** it) -> void* {
        auto* arg = *it ? static_cast<int*>(*it) : static_cast<Method*>(m)->args;
        *it = arg + 1;
        return arg;
    };
    api.il2cppParam = [](void* m, uint32_t i) -> void* { return &static_cast<Method*>(m)->args[i]; };
    api.invoke = &Invoke;
    api.objects = true;
    // Unity 6's handles are addresses: one that lost its high half anywhere on the way names nothing here, and fails.
    api.handleNew = [](void* obj, int pin) -> GcHandle {
        if (obj == game.cameras && pin == 1 && !game.pinned) { game.pinned = true; return kHandle | 8; }
        if (gBufferHandle && !game.eventCamera) { game.eventCamera = obj; return kHandle | 10; }
        if (game.held) return 0;
        game.held = obj;
        return kHandle | 7;
    };
    api.handleTarget = [](GcHandle id) -> void* {
        if (id == (kHandle | 8) && game.pinned) return game.cameras;
        if (id == (kHandle | 9)) return &game;
        if (id == (kHandle | 10)) return game.eventCamera;
        return id == (kHandle | 7) ? game.held : nullptr;
    };
    api.handleFree = [](GcHandle id) {
        if (id == (kHandle | 7)) game.held = nullptr;
        if (id == (kHandle | 8)) game.pinned = false;
        if (id == (kHandle | 10)) game.eventCamera = nullptr;
    };
    return api;
}

bool Exercise(Runtime runtime)
{
    game = {};
    Asset first{&urp,1.0f}, next{&urp,0.8f}, hdrp{&other,1.0f};
    game.active = &first;
    const Api api = Fake(runtime);
    Images images{};
    images.found[0] = &screen;
    images.found[kUrpImage] = &urp;
    Outcome out;
    const UrpTarget performance{3840,2160,0.5f}, quality{3840,2160,2.0f/3.0f};
    auto apply = [&](UrpTarget target, uint32_t w = 0, uint32_t h = 0) {
        ApplyDisplay(api, images, w, h, target, out);
    };
    // The old screen matches the selected scene. Recover native UI before applying a scale.
    game.width = 1920;
    game.height = 1080;
    apply(performance);
    CHECK(out.urp.waiting && !out.urp.ready && !game.scaleWrites && game.screenWrites == 1);
    CHECK(game.pendingWidth == 3840 && game.pendingHeight == 2160);
    apply(performance,1920,1080);
    CHECK(!out.urp.ready && !game.scaleWrites && game.screenWrites == 1);
    game.width = game.pendingWidth;
    game.height = game.pendingHeight;
    apply(performance);
    CHECK(out.urp.ready && out.urp.owned && first.scale == 0.5f && game.held == &first);
    apply(performance,1920,1080);
    CHECK(game.scaleWrites == 1 && game.screenWrites == 1);
    apply(quality,2560,1440);
    CHECK(out.urp.ready && first.scale == quality.scale && game.screenWrites == 1);
    game.active = &next;
    apply(quality);
    CHECK(first.scale == 1.0f && next.scale == quality.scale && game.held == &next);
    apply({});
    CHECK(!game.held && next.scale == 0.8f);
    game.active = &first;
    apply(performance);
    first.scale = 0.75f;
    apply(performance);
    apply(performance);
    CHECK(!out.urp.ready && !game.held && first.scale == 0.75f);
    apply({});
    CHECK(first.scale == 0.75f);
    game.clamp = true;
    apply(performance);
    CHECK(!out.urp.ready && !game.held && first.scale == 0.75f);
    game.clamp = false;
    apply({});
    game.refuse = true;
    apply(performance);
    CHECK(!out.urp.ready && !game.held && first.scale == 0.75f);
    game.refuse = false;
    scaleMethods[1].args[0] = 8;
    apply(quality,2560,1440);
    CHECK(!out.urp.ready && !game.held && game.screenWrites == 1 && first.scale == 0.75f);
    scaleMethods[1].args[0] = 12;
    game.mode = 3;
    apply(performance);
    CHECK(out.urp.ready && first.scale == 0.5f && game.screenWrites == 1);
    apply({3840,2160,1.0f});
    CHECK(out.urp.ready && first.scale == 1.0f);
    apply({});
    CHECK(first.scale == 0.75f && !game.held);
    game.active = &hdrp;
    apply(performance);
    CHECK(out.scriptable && !out.urp.identified && hdrp.scale == 1.0f && !game.held);
    game.active = nullptr;
    apply(performance,1920,1080);
    CHECK(out.builtin && out.windowed && !strcmp(out.why,"windowed") && game.screenWrites == 1);
    out = {};
    apply(performance);
    CHECK(out.windowed && !strcmp(out.why,"windowed") && game.screenWrites == 1);
    game.mode = 1;
    apply(performance);
    CHECK(!out.windowed && !*out.why && game.screenWrites == 1);
    apply(performance,1920,1080);
    CHECK(!out.scriptable && !out.urp.identified && game.screenWrites == 2 && game.pendingWidth == 1920);
    return true;
}

// urpdirect.1: the DirectX 11 bridge's target. Only URP is served through it, and without a scale only for its vectors.
bool BridgeTarget(Runtime runtime)
{
    game = {};
    Asset asset{&urp,0.8f};
    game.active = &asset;
    const Api api = Fake(runtime);
    Images images{};
    images.found[0] = &screen;
    images.found[kUrpImage] = &urp;
    Outcome out;
    const UrpTarget motion{3840,2160,0.0f,false,true}, quality{3840,2160,2.0f/3.0f,true,true};
    auto apply = [&](UrpTarget target, uint32_t w = 0, uint32_t h = 0) {
        ApplyDisplay(api, images, w, h, target, out);
    };
    // Its vectors alone: ready for the motion pass with the game's scale and its smaller Screen left as they are, even
    // when a resolution was asked for before the pipeline was known.
    game.width = 1920;
    game.height = 1080;
    apply(motion,2560,1440);
    CHECK(out.scriptable && out.urp.identified && out.urp.ready && !out.urp.owned && !*out.why);
    CHECK(!game.screenWrites && !game.scaleWrites && !game.held && asset.scale == 0.8f);
    game.width = 3840;
    game.height = 2160;
    apply(quality);
    CHECK(out.urp.ready && out.urp.owned && asset.scale == quality.scale && game.held == &asset);
    // DLSS off again, or the game's own resolution: the game's scale comes back and its vectors stay asked for.
    apply(motion);
    CHECK(out.urp.ready && !out.urp.owned && asset.scale == 0.8f && !game.held && !game.screenWrites);
    // A game that changed the scale itself keeps its own.
    apply(quality);
    asset.scale = 0.5f;
    apply(motion);
    CHECK(out.urp.ready && !game.held && asset.scale == 0.5f);
    // The built-in pipeline: Screen.SetResolution as before, and no part of the OptiScaler route's camera choice.
    game.active = nullptr;
    apply(motion,1920,1080);
    CHECK(!out.scriptable && !out.builtin && !out.urp.identified && !*out.why);
    CHECK(game.screenWrites == 1 && game.pendingWidth == 1920 && game.pendingHeight == 1080);
    game.mode = 3;
    apply(motion,1920,1080);
    CHECK(!out.builtin && !strcmp(out.why,"windowed") && game.screenWrites == 1);
    // A pass for the camera alone leaves the refusal for the menu to say.
    apply(motion);
    CHECK(!out.windowed && !strcmp(out.why,"windowed") && game.screenWrites == 1);

    // A target the pass never confirms is looked at again after a while, not every frame.
    gOutcome = {};
    gDesired = {};
    gCheckedAt = GetTickCount64();
    CHECK(WantUrp(motion) && !WantUrp(motion));
    gCheckedAt -= 250;
    CHECK(WantUrp(motion));
    gOutcome.urp.checked = motion;
    CHECK(!WantUrp(motion) && WantUrp(quality));
    gOutcome = {};
    gDesired = {};
    return true;
}

bool BuiltinCameras()
{
    game = {};
    Images images{};
    images.found[0] = &screen;
    Api api = Fake(Runtime::eMono);
    Camera world, ui, aux;
    ui.ortho = true;
    aux.texture = &game;
    game.cameras[0] = &ui;
    game.cameras[1] = &world;
    game.cameras[2] = &aux;
    game.count = 3;
    const auto selectCamera = [&]() { return SelectCamera(api,images,true); };
    CHECK(!SelectCamera(api,images,false).camera);
    CHECK(!SelectCamera(Fake(Runtime::eIl2cpp),images,true).camera);
    const auto selected = selectCamera();
    CHECK(selected.camera == &world && selected.untagged && !game.pinned);
    Outcome out;
    gBufferHandle = kHandle | 9;
    SceneEventOn(api,images,true,selected,out.event);
    MainCamera(api,images,selected,true,out);
    CHECK(out.event && world.attached && world.depth == 5 && out.vectors);
    CHECK(!ui.attached && !aux.attached && ui.depth == 1 && aux.depth == 1);
    aux.texture = nullptr;
    const auto ambiguous = selectCamera();
    CHECK(!ambiguous.camera && !strcmp(ambiguous.why,"ambiguous_camera") && !game.pinned);
    SceneEventOn(api,images,true,ambiguous,out.event);
    MainCamera(api,images,ambiguous,true,out);
    CHECK(!out.event && !world.attached && world.depth == 1 && !game.held && !game.eventCamera);
    const auto allocate = api.handleNew;
    api.handleNew = [](void*, int) -> GcHandle { return 0; };
    SceneEventOn(api,images,true,selected,out.event);
    MainCamera(api,images,selected,true,out);
    CHECK(!out.event && !world.attached && world.depth == 1 && !out.vectors);
    api.handleNew = allocate;
    gBufferHandle = 0;
    world.depth = 5;
    MainCamera(api,images,selected,true,out);
    MainCamera(api,images,{},false,out);
    CHECK(!game.held && world.depth == 5);
    game.tagged = &aux;
    CHECK(selectCamera().camera == &aux && !selectCamera().untagged);
    game.tagged = nullptr;
    aux.display = 1;
    CHECK(selectCamera().camera == &world);
    world.width /= 2;
    CHECK(!selectCamera().camera);
    world.width *= 2;
    world.stereo = true;
    CHECK(!selectCamera().camera);
    world.stereo = false;
    world.enabled = false;
    CHECK(!selectCamera().camera);
    world.enabled = true;
    world.kind = 4;
    CHECK(!selectCamera().camera);
    world.kind = 1;
    game.failRead = true;
    CHECK(!selectCamera().camera && !game.pinned);
    game.failRead = false;
    game.invalidArray = true;
    CHECK(!selectCamera().camera && !game.pinned);
    game.invalidArray = false;
    game.count = 33;
    CHECK(!selectCamera().camera && !game.pinned);
    game.count = 3;
    api.arrayAddr = nullptr;
    CHECK(!selectCamera().camera && !game.pinned);
    return true;
}

// Where Mono has both kinds of handle calls, the three that take the whole handle are the ones used. A module with
// neither kind has no object calls.
bool MonoHandles()
{
    Api api;
    CHECK(BindMonoHandles(GetModuleHandleW(nullptr),api));
    int object = 0;
    const GcHandle handle = api.handleNew(&object,0);
    CHECK(handle == reinterpret_cast<GcHandle>(&object) && api.handleTarget(handle) == &object);
    CHECK(reinterpret_cast<void*>(api.handleFree) == reinterpret_cast<void*>(&mono_gchandle_free_v2));
    CHECK(!BindMonoHandles(GetModuleHandleW(L"kernel32.dll"),api));
    return true;
}
}

int main()
{
    if (!MonoHandles()) return 1;
    if (!Exercise(scene_feed::unity_screen::Runtime::eMono) || !Exercise(scene_feed::unity_screen::Runtime::eIl2cpp)) return 1;
    if (!BridgeTarget(scene_feed::unity_screen::Runtime::eMono) || !BridgeTarget(scene_feed::unity_screen::Runtime::eIl2cpp)) return 1;
    if (!BuiltinCameras()) return 1;
    std::puts("Unity handle calls, URP scale, built-in window guard, camera selection, event and vector ownership passed");
    return 0;
}
