// SceneFeed live: what the feed asks of a Unity game (unity_screen.h).
#include "scene_feed/unity_screen.h"
#include "single_module.h"
#if defined(SCENEFEED_URP_PAYLOAD)
#include "scene_feed_urp/urp_payload.h"
#endif
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <mutex>

namespace scene_feed::unity_screen
{
namespace
{
// How long a posted ask may wait for the main thread to take it.
constexpr ULONGLONG kAskTimeoutMs = 5000;
// The type codes Mono and IL2CPP share (MONO_TYPE_* / IL2CPP_TYPE_*).
constexpr int kTypeBoolean = 0x02;
constexpr int kTypeInt32 = 0x08;
constexpr int kTypeValueType = 0x11;   // an enum such as UnityEngine.FullScreenMode
// UnityEngine.FullScreenMode.
constexpr int kExclusiveFullScreen = 0;
constexpr int kFullScreenWindow = 1;
// UnityEngine.Rendering.CameraEvent.AfterEverything (UnityCsReference, GraphicsEnums.cs): after the camera has
// rendered everything of its own, image effects and the final copy to its target included.
constexpr int kAfterEverything = 20;
// The plugin event's id. SceneEvent does not look at it.
constexpr int kEventId = 0x52545846;
// UnityEngine.DepthTextureMode.MotionVectors (floor.1).
constexpr int kMotionVectors = 4;

void Log(const wchar_t* format, ...) noexcept
{
    wchar_t line[700]{};
    va_list arguments;
    va_start(arguments, format);
    const int prefix = swprintf_s(line, L"SCENEFEED_LIVE unity ");
    if (prefix > 0) _vsnwprintf_s(line + prefix, std::size(line) - prefix, _TRUNCATE, format, arguments);
    va_end(arguments);
    single_module::Log(line);
}

std::mutex gMutex;
HHOOK gHook = nullptr;
DWORD gThread = 0;
UINT gMessage = 0;
bool gPending = false;
ULONGLONG gPostedMs = 0;
uint32_t gWidth = 0, gHeight = 0;
bool gEvent = false;
std::atomic<Projection> gProjection{Projection::eUnknown};   // MainCameraProjection
bool gCameraOnly = false;   // the ask on its way is AskCamera's: the main camera's pass alone (floor.1)
// The main thread is inside a pass (the ask was taken, its outcome is not in yet). An ask posted now would be lost
// when that pass takes its hook away, so none is: with a pass every few seconds (floor.1) the gap is met more often.
bool gRunning = false;
Outcome gOutcome;
UrpTarget gDesired, gPostedTarget; // under gMutex, including cancellation while the message is pending
ULONGLONG gCheckedAt = 0;

// The scene event.
std::atomic<SceneDone> gSceneDone{nullptr};
std::atomic<uint64_t> gEvents{0};
// floor.2: cameras the scene event was put on, one after the other (SceneCameras).
std::atomic<uint64_t> gSceneCameras{0};

// Unity's render thread, at CameraEvent.AfterEverything of the camera the command buffer is on (UnityRenderingEvent:
// void UNITY_INTERFACE_API (int eventId), stdcall where that means anything).
void __stdcall SceneEvent(int)
{
    gEvents.fetch_add(1, std::memory_order_relaxed);
    if (const SceneDone done = gSceneDone.load(std::memory_order_acquire)) done();
}

// A garbage-collector handle of the game's runtime. Since Unity 6 it is an address, before that a 32-bit number: a
// number comes back the same in the wider type, an address cut to 32 bits faults at its first use.
using GcHandle = uintptr_t;

// Only the main thread's pass (the hook) uses these, and one pass runs at a time (gPending).
GcHandle gBufferHandle = 0;   // the CommandBuffer (a strong GC handle: it outlives any one camera)
GcHandle gCameraHandle = 0;   // the camera the command buffer is on (0: none)
// floor.1: the camera whose motion vectors a pass switched on (0: none; never one that had them on already).
GcHandle gVectorsHandle = 0;
// What the feed wants of the next pass (WantVectors).
std::atomic<bool> gWantVectors{false};
// What the last pass said of the main camera, so that a pass every few seconds logs only what changed (the main
// thread's own).
const char* gVectorsLogged = "";
const char* gSelectionLogged = "";
float gFovLogged = -1.0f;

// ---------------------------------------------------------------- the scripting runtimes' C API
template <typename Function>
bool Bind(HMODULE module, const char* name, Function& function) noexcept
{
    function = reinterpret_cast<Function>(GetProcAddress(module, name));
    return function != nullptr;
}

constexpr const wchar_t* kMonoModules[] = { L"mono-2.0-bdwgc.dll", L"mono-2.0-sgen.dll", L"mono.dll" };
constexpr const wchar_t* kIl2cppModule = L"GameAssembly.dll";

HMODULE MonoModule() noexcept
{
    for (const wchar_t* name : kMonoModules)
        if (const HMODULE module = GetModuleHandleW(name)) return module;
    return nullptr;
}

// The calls both runtimes have, as one table.
struct Api
{
    Runtime runtime = Runtime::eNone;
    void* (*attach)(void*) = nullptr;               // thread_attach(domain)
    void* domain = nullptr;
    void* (*classFromName)(void*, const char*, const char*) = nullptr;
    void* (*classMethods)(void*, void**) = nullptr; // class_get_methods(class, &iterator)
    const char* (*methodName)(void*) = nullptr;
    void* (*invoke)(void*, void*, void**, void**) = nullptr;
    void* (*unbox)(void*) = nullptr;
    // Optional, only for positively identifying the active URP asset and its float property.
    void* (*objectClass)(void*) = nullptr;
    void* (*returnType)(void*) = nullptr; // Mono signature / IL2CPP method
    uint32_t (*methodFlags)(void*, uint32_t*) = nullptr;
    int (*typeCode)(void*) = nullptr;
    // Mono describes parameters through the method's signature, IL2CPP on the method itself.
    void* (*monoSignature)(void*) = nullptr;
    uint32_t (*monoParamCount)(void*) = nullptr;
    void* (*monoParams)(void*, void**) = nullptr;
    uint32_t (*il2cppParamCount)(void*) = nullptr;
    void* (*il2cppParam)(void*, uint32_t) = nullptr;
    // Finding UnityEngine's images.
    void (*monoAssemblyForeach)(void (*)(void*, void*), void*) = nullptr;
    void* (*monoAssemblyImage)(void*) = nullptr;
    const char* (*imageName)(void*) = nullptr;
    void** (*il2cppAssemblies)(void*, size_t*) = nullptr;
    void* (*il2cppAssemblyImage)(void*) = nullptr;
    // Objects and handles, for the scene event (optional: SetResolution needs none of them).
    void* (*monoObjectNew)(void*, void*) = nullptr;   // mono_object_new(domain, class)
    void* (*il2cppObjectNew)(void*) = nullptr;        // il2cpp_object_new(class)
    void (*objectInit)(void*) = nullptr;              // runtime_object_init(object): the parameterless constructor
    // gchandle_new(object, pinned): Mono's flag is a 32-bit mono_bool, IL2CPP's a bool; 0 reads as false in both.
    GcHandle (*handleNew)(void*, int) = nullptr;
    void* (*handleTarget)(GcHandle) = nullptr;
    void (*handleFree)(GcHandle) = nullptr;
    bool objects = false;                             // all of the above were found
    // Optional Mono array access for built-in players without a tagged Camera.main.
    void* (*arrayClass)(void*, uint32_t) = nullptr;
    uintptr_t (*arrayLength)(void*) = nullptr;
    char* (*arrayAddr)(void*, int, uintptr_t) = nullptr;
    // IL2CPP only (optional): an engine call by name, for a property whose managed accessor the build stripped.
    void* (*il2cppResolveIcall)(const char*) = nullptr;
};

// Mono's three handle calls, all of one kind. Unity 6's handles are addresses, and its plain gchandle_get_target and
// gchandle_free still take 32 bits: they cut the handle themselves, and get_target then reads memory that is not there.
// The _v2 calls take it whole. Unity 2019 and 2020 have only the plain ones, and handles that are numbers. IL2CPP has
// one set of calls, which takes an address whole in Unity 6.
bool BindMonoHandles(HMODULE module, Api& api)
{
    if (Bind(module, "mono_gchandle_new_v2", api.handleNew) && Bind(module, "mono_gchandle_get_target_v2", api.handleTarget)
        && Bind(module, "mono_gchandle_free_v2", api.handleFree)) return true;
    return Bind(module, "mono_gchandle_new", api.handleNew) && Bind(module, "mono_gchandle_get_target", api.handleTarget)
        && Bind(module, "mono_gchandle_free", api.handleFree);
}

bool LoadMono(HMODULE module, Api& api)
{
    void* (*rootDomain)() = nullptr;
    const bool bound = Bind(module, "mono_get_root_domain", rootDomain) && Bind(module, "mono_thread_attach", api.attach)
        && Bind(module, "mono_class_from_name", api.classFromName) && Bind(module, "mono_class_get_methods", api.classMethods)
        && Bind(module, "mono_method_get_name", api.methodName) && Bind(module, "mono_runtime_invoke", api.invoke)
        && Bind(module, "mono_object_unbox", api.unbox) && Bind(module, "mono_type_get_type", api.typeCode)
        && Bind(module, "mono_method_signature", api.monoSignature)
        && Bind(module, "mono_signature_get_param_count", api.monoParamCount)
        && Bind(module, "mono_signature_get_params", api.monoParams)
        && Bind(module, "mono_assembly_foreach", api.monoAssemblyForeach)
        && Bind(module, "mono_assembly_get_image", api.monoAssemblyImage) && Bind(module, "mono_image_get_name", api.imageName);
    if (!bound) return false;
    api.objects = Bind(module, "mono_object_new", api.monoObjectNew) && Bind(module, "mono_runtime_object_init", api.objectInit)
        && BindMonoHandles(module, api);
    Bind(module, "mono_object_get_class", api.objectClass);
    Bind(module, "mono_signature_get_return_type", api.returnType);
    Bind(module, "mono_method_get_flags", api.methodFlags);
    Bind(module, "mono_array_class_get", api.arrayClass);
    Bind(module, "mono_array_length", api.arrayLength);
    Bind(module, "mono_array_addr_with_size", api.arrayAddr);
    void* (*currentDomain)() = nullptr;
    if (Bind(module, "mono_domain_get", currentDomain)) api.domain = currentDomain();
    if (!api.domain) api.domain = rootDomain();
    api.runtime = Runtime::eMono;
    return api.domain != nullptr;
}

bool LoadIl2cpp(HMODULE module, Api& api)
{
    void* (*domainGet)() = nullptr;
    const bool bound = Bind(module, "il2cpp_domain_get", domainGet) && Bind(module, "il2cpp_thread_attach", api.attach)
        && Bind(module, "il2cpp_class_from_name", api.classFromName) && Bind(module, "il2cpp_class_get_methods", api.classMethods)
        && Bind(module, "il2cpp_method_get_name", api.methodName) && Bind(module, "il2cpp_runtime_invoke", api.invoke)
        && Bind(module, "il2cpp_object_unbox", api.unbox) && Bind(module, "il2cpp_type_get_type", api.typeCode)
        && Bind(module, "il2cpp_method_get_param_count", api.il2cppParamCount)
        && Bind(module, "il2cpp_method_get_param", api.il2cppParam)
        && Bind(module, "il2cpp_domain_get_assemblies", api.il2cppAssemblies)
        && Bind(module, "il2cpp_assembly_get_image", api.il2cppAssemblyImage) && Bind(module, "il2cpp_image_get_name", api.imageName);
    if (!bound) return false;
    api.objects = Bind(module, "il2cpp_object_new", api.il2cppObjectNew) && Bind(module, "il2cpp_runtime_object_init", api.objectInit)
        && Bind(module, "il2cpp_gchandle_new", api.handleNew) && Bind(module, "il2cpp_gchandle_get_target", api.handleTarget)
        && Bind(module, "il2cpp_gchandle_free", api.handleFree);
    Bind(module, "il2cpp_resolve_icall", api.il2cppResolveIcall);
    Bind(module, "il2cpp_object_get_class", api.objectClass);
    Bind(module, "il2cpp_method_get_return_type", api.returnType);
    Bind(module, "il2cpp_method_get_flags", api.methodFlags);
    api.domain = domainGet();
    api.runtime = Runtime::eIl2cpp;
    return api.domain != nullptr;
}

// An image name, with or without ".dll", is `wanted`.
bool ImageIs(const char* name, const char* wanted) noexcept
{
    if (!name || !wanted) return false;
    const size_t length = strlen(wanted);
    return !_strnicmp(name, wanted, length) && (!name[length] || !_stricmp(name + length, ".dll"));
}

// UnityEngine's runtime classes: in UnityEngine.CoreModule since Unity 2017.2, in UnityEngine before.
constexpr const char* kEngineImages[] = { "UnityEngine.CoreModule", "UnityEngine", "Unity.RenderPipelines.Universal.Runtime" };
constexpr size_t kUrpImage = 2;

struct MonoSearch
{
    const Api* api;
    void* images[std::size(kEngineImages)];
};
void MonoVisit(void* assembly, void* user)
{
    MonoSearch& search = *static_cast<MonoSearch*>(user);
    void* image = assembly ? search.api->monoAssemblyImage(assembly) : nullptr;
    const char* name = image ? search.api->imageName(image) : nullptr;
    for (size_t index = 0; index < std::size(kEngineImages); ++index)
        if (!search.images[index] && ImageIs(name, kEngineImages[index])) search.images[index] = image;
}

struct Images
{
    void* found[std::size(kEngineImages)]{};
};
Images EngineImages(const Api& api)
{
    Images images;
    if (api.runtime == Runtime::eMono) {
        MonoSearch search{&api, {}};
        api.monoAssemblyForeach(&MonoVisit, &search);
        for (size_t index = 0; index < std::size(kEngineImages); ++index) images.found[index] = search.images[index];
    } else {
        size_t count = 0;
        void** assemblies = api.il2cppAssemblies(api.domain, &count);
        for (size_t at = 0; assemblies && at < count && at < 100000; ++at) {
            void* image = assemblies[at] ? api.il2cppAssemblyImage(assemblies[at]) : nullptr;
            const char* name = image ? api.imageName(image) : nullptr;
            for (size_t index = 0; index < std::size(kEngineImages); ++index)
                if (!images.found[index] && ImageIs(name, kEngineImages[index])) images.found[index] = image;
        }
    }
    return images;
}

void* EngineClass(const Api& api, const Images& images, const char* space, const char* name)
{
    for (size_t i = 0; i < kUrpImage; ++i)
        if (images.found[i])
            if (void* type = api.classFromName(images.found[i], space, name)) return type;
    return nullptr;
}

// A method of `type` named `name` with `count` parameters; with `third` >= 0, two int32 first and a third of that
// type code (SetResolution's overloads: (int, int, bool) and (int, int, FullScreenMode)).
void* FindMethod(const Api& api, void* type, const char* name, uint32_t count, int third = -1)
{
    if (!type) return nullptr;
    void* iterator = nullptr;
    for (int guard = 0; guard < 4096; ++guard) {
        void* method = api.classMethods(type, &iterator);
        if (!method) break;
        const char* found = api.methodName(method);
        if (!found || strcmp(found, name)) continue;
        int codes[4] = {-1, -1, -1, -1};
        uint32_t params = 0;
        if (api.runtime == Runtime::eMono) {
            void* signature = api.monoSignature(method);
            if (!signature) continue;
            params = api.monoParamCount(signature);
            void* at = nullptr;
            for (uint32_t index = 0; index < params && index < 4; ++index) {
                void* param = api.monoParams(signature, &at);
                codes[index] = param ? api.typeCode(param) : -1;
            }
        } else {
            params = api.il2cppParamCount(method);
            for (uint32_t index = 0; index < params && index < 4; ++index) {
                void* param = api.il2cppParam(method, index);
                codes[index] = param ? api.typeCode(param) : -1;
            }
        }
        if (params != count) continue;
        if (third < 0) return method;
        if (codes[0] == kTypeInt32 && codes[1] == kTypeInt32 && codes[2] == third) return method;
    }
    return nullptr;
}

// A static getter that returns an int, an enum or a bool; false when it threw or is missing.
bool GetInt(const Api& api, void* method, int& value)
{
    if (!method) return false;
    void* exception = nullptr;
    void* boxed = api.invoke(method, nullptr, nullptr, &exception);
    if (exception || !boxed) return false;
    void* raw = api.unbox(boxed);
    if (!raw) return false;
    value = *static_cast<const int*>(raw);
    return true;
}
bool GetBool(const Api& api, void* method, bool& value)
{
    if (!method) return false;
    void* exception = nullptr;
    void* boxed = api.invoke(method, nullptr, nullptr, &exception);
    if (exception || !boxed) return false;
    void* raw = api.unbox(boxed);
    if (!raw) return false;
    value = *static_cast<const uint8_t*>(raw) != 0;
    return true;
}

// Screen.SetResolution. "" when it was called and returned.
const char* SetResolution(const Api& api, void* screen, uint32_t width, uint32_t height, Outcome& out)
{
    int before = -1;
    if (GetInt(api, FindMethod(api, screen, "get_width", 0), before)) out.beforeWidth = before;
    if (GetInt(api, FindMethod(api, screen, "get_height", 0), before)) out.beforeHeight = before;

    int w = int(width), h = int(height);
    // Unity 2018.1 and later: the full-screen mode the game has now goes back in as it is.
    if (void* set = FindMethod(api, screen, "SetResolution", 3, kTypeValueType)) {
        int mode = -1;
        if (!GetInt(api, FindMethod(api, screen, "get_fullScreenMode", 0), mode)) return "no_fullscreen_mode";
        out.mode = mode;
        if (mode != kExclusiveFullScreen && mode != kFullScreenWindow) return "windowed";
        void* arguments[] = {&w, &h, &mode};
        void* exception = nullptr;
        api.invoke(set, nullptr, arguments, &exception);
        return exception ? "exception" : "";
    }
    // Older: full screen or not.
    if (void* set = FindMethod(api, screen, "SetResolution", 3, kTypeBoolean)) {
        bool fullscreen = false;
        if (!GetBool(api, FindMethod(api, screen, "get_fullScreen", 0), fullscreen)) return "no_fullscreen_mode";
        out.mode = fullscreen ? kFullScreenWindow : 3;
        if (!fullscreen) return "windowed";
        uint8_t flag = 1;
        void* arguments[] = {&w, &h, &flag};
        void* exception = nullptr;
        api.invoke(set, nullptr, arguments, &exception);
        return exception ? "exception" : "";
    }
    return "no_set_resolution";
}

// camera.AddCommandBuffer / RemoveCommandBuffer(CameraEvent.AfterEverything, buffer). False when it threw.
bool CameraBuffer(const Api& api, void* method, void* camera, void* buffer)
{
    if (!method || !camera || !buffer) return false;
    int when = kAfterEverything;
    void* arguments[] = {&when, buffer};   // a value type goes by its address, an object as itself
    void* exception = nullptr;
    api.invoke(method, camera, arguments, &exception);
    return exception == nullptr;
}

struct CameraChoice
{
    void* camera = nullptr;
    const char* why = "no_main_camera";
    bool untagged = false;
};

// The scene event and motion request must refer to the same selected camera.
const char* SceneEventOn(const Api& api, const Images& images, bool on, CameraChoice chosen, bool& attached)
{
    attached = gCameraHandle != 0;
    if (!api.objects) return "no_object_api";
    void* const cameraClass = EngineClass(api, images, "UnityEngine", "Camera");
    void* const add = FindMethod(api, cameraClass, "AddCommandBuffer", 2);
    void* const remove = FindMethod(api, cameraClass, "RemoveCommandBuffer", 2);
    if (!cameraClass || !add || !remove) return "no_camera_class";
    void* buffer = gBufferHandle ? api.handleTarget(gBufferHandle) : nullptr;
    void* previous = gCameraHandle ? api.handleTarget(gCameraHandle) : nullptr;

    if (!on || !chosen.camera) {
        if (previous && buffer) CameraBuffer(api, remove, previous, buffer);   // a camera already destroyed throws: fine
        if (gCameraHandle) api.handleFree(gCameraHandle);
        gCameraHandle = 0;
        attached = false;
        return on ? chosen.why : "detached";
    }

    void* const camera = chosen.camera;

    if (!buffer) {
        void* const bufferClass = EngineClass(api, images, "UnityEngine.Rendering", "CommandBuffer");
        void* const issue = FindMethod(api, bufferClass, "IssuePluginEvent", 2);
        if (!bufferClass || !issue) return "no_command_buffer";
        void* const made = api.runtime == Runtime::eMono ? api.monoObjectNew(api.domain, bufferClass) : api.il2cppObjectNew(bufferClass);
        if (!made) return "no_command_buffer";
        api.objectInit(made);
        void* callback = reinterpret_cast<void*>(&SceneEvent);
        int id = kEventId;
        void* arguments[] = {&callback, &id};
        void* exception = nullptr;
        api.invoke(issue, made, arguments, &exception);
        if (exception) return "exception";
        if (gBufferHandle) api.handleFree(gBufferHandle);
        gBufferHandle = api.handleNew(made, 0);
        if (!gBufferHandle || api.handleTarget(gBufferHandle) != made) {
            if (gBufferHandle) api.handleFree(gBufferHandle);
            gBufferHandle = 0;
            return "no_command_buffer";
        }
        buffer = made;
    }

    // A scene change can move the event to a different camera.
    const bool moved = previous && previous != camera;
    if (moved) CameraBuffer(api, remove, previous, buffer);
    if (previous != camera) {
        if (gCameraHandle) api.handleFree(gCameraHandle);
        gCameraHandle = api.handleNew(camera, 0);
        if (!gCameraHandle || api.handleTarget(gCameraHandle) != camera) {
            if (gCameraHandle) api.handleFree(gCameraHandle);
            gCameraHandle = 0;
            attached = false;
            return "no_camera_handle";
        }
    }
    // Off first: put on twice, it would run twice. What the game took off itself comes back here too.
    CameraBuffer(api, remove, camera, buffer);
    if (!CameraBuffer(api, add, camera, buffer)) {
        if (gCameraHandle) api.handleFree(gCameraHandle);
        gCameraHandle = 0;
        attached = false;
        return "exception";
    }
    if (previous != camera) gSceneCameras.fetch_add(1, std::memory_order_relaxed);
    attached = true;
    return moved ? "moved" : "attached";
}

// ---------------------------------------------------------------- the main camera's motion vectors and lens (floor.1)
// An instance getter that returns an int or an enum, a float, or a bool; false when it threw or is missing.
bool GetIntOf(const Api& api, void* method, void* object, int& value)
{
    if (!method || !object) return false;
    void* exception = nullptr;
    void* boxed = api.invoke(method, object, nullptr, &exception);
    void* raw = !exception && boxed ? api.unbox(boxed) : nullptr;
    if (!raw) return false;
    value = *static_cast<const int*>(raw);
    return true;
}
bool GetFloatOf(const Api& api, void* method, void* object, float& value)
{
    if (!method || !object) return false;
    void* exception = nullptr;
    void* boxed = api.invoke(method, object, nullptr, &exception);
    void* raw = !exception && boxed ? api.unbox(boxed) : nullptr;
    if (!raw) return false;
    value = *static_cast<const float*>(raw);
    return true;
}
bool GetBoolOf(const Api& api, void* method, void* object, bool& value)
{
    if (!method || !object) return false;
    void* exception = nullptr;
    void* boxed = api.invoke(method, object, nullptr, &exception);
    void* raw = !exception && boxed ? api.unbox(boxed) : nullptr;
    if (!raw) return false;
    value = *static_cast<const uint8_t*>(raw) != 0;
    return true;
}

// Camera.main is a tag lookup. For a verified built-in Mono player with no tag, accept only
// one active, on-screen perspective game camera. An unreadable candidate prevents a decision.
CameraChoice SelectCamera(const Api& api, const Images& images, bool builtin)
{
    if (!api.objects) return {nullptr, "no_object_api"};
    void* const type = EngineClass(api, images, "UnityEngine", "Camera");
    void* const main = FindMethod(api, type, "get_main", 0);
    if (!main) return {nullptr, "no_camera_class"};
    void* exception = nullptr;
    void* const tagged = api.invoke(main, nullptr, nullptr, &exception);
    if (exception) return {nullptr, "exception"};
    if (tagged) return {tagged, "main"};
    if (!builtin || api.runtime != Runtime::eMono) return {};
    if (!api.objectClass || !api.arrayClass || !api.arrayLength || !api.arrayAddr)
        return {nullptr, "no_camera_array_api"};

    void* const all = FindMethod(api, type, "get_allCameras", 0);
    void* const screen = EngineClass(api, images, "UnityEngine", "Screen");
    void* const behaviour = EngineClass(api, images, "UnityEngine", "Behaviour");
    void* const active = FindMethod(api, behaviour, "get_isActiveAndEnabled", 0);
    void* const kind = FindMethod(api, type, "get_cameraType", 0);
    void* const display = FindMethod(api, type, "get_targetDisplay", 0);
    void* const target = FindMethod(api, type, "get_targetTexture", 0);
    void* const ortho = FindMethod(api, type, "get_orthographic", 0);
    void* const stereo = FindMethod(api, type, "get_stereoEnabled", 0);
    void* const pixelWidth = FindMethod(api, type, "get_pixelWidth", 0);
    void* const pixelHeight = FindMethod(api, type, "get_pixelHeight", 0);
    int width = 0, height = 0;
    if (!all || !active || !kind || !display || !target || !ortho || !stereo || !pixelWidth || !pixelHeight
        || !GetInt(api, FindMethod(api, screen, "get_width", 0), width) || width <= 0
        || !GetInt(api, FindMethod(api, screen, "get_height", 0), height) || height <= 0)
        return {nullptr, "no_camera_metadata"};

    void* const arrayType = api.arrayClass(type, 1);
    void* const array = api.invoke(all, nullptr, nullptr, &exception);
    if (exception || !array || !arrayType || api.objectClass(array) != arrayType)
        return {nullptr, "invalid_camera_array"};
    const GcHandle pin = api.handleNew(array, 1);
    if (!pin) return {nullptr, "camera_array_handle"};
    const auto choose = [&]() -> CameraChoice {
        if (api.handleTarget(pin) != array) return {nullptr, "camera_array_handle"};
        const uintptr_t count = api.arrayLength(array);
        if (count > 32) return {nullptr, "camera_limit"};
        CameraChoice result;
        for (uintptr_t i = 0; i < count; ++i) {
            void* camera = nullptr;
            const char* slot = api.arrayAddr(array, int(sizeof(camera)), i);
            if (slot) std::memcpy(&camera, slot, sizeof(camera));
            if (!camera || api.objectClass(camera) != type) return {nullptr, "invalid_camera"};
            bool enabled = false, orthographic = false, vr = false;
            int cameraType = 0, monitor = -1, w = 0, h = 0;
            if (!GetBoolOf(api, active, camera, enabled) || !GetIntOf(api, kind, camera, cameraType)
                || !GetIntOf(api, display, camera, monitor) || !GetBoolOf(api, ortho, camera, orthographic)
                || !GetBoolOf(api, stereo, camera, vr)) return {nullptr, "camera_read_failed"};
            if (!enabled || cameraType != 1 || monitor != 0 || orthographic || vr) continue;
            void* const texture = api.invoke(target, camera, nullptr, &exception);
            if (exception) return {nullptr, "camera_read_failed"};
            if (texture) continue;
            if (!GetIntOf(api, pixelWidth, camera, w) || !GetIntOf(api, pixelHeight, camera, h))
                return {nullptr, "camera_read_failed"};
            if (w != width || h != height) continue;
            if (result.camera) return {nullptr, "ambiguous_camera"};
            result = {camera, "unique_fullscreen_camera", true};
        }
        return result;
    };
    const CameraChoice selected = choose();
    api.handleFree(pin);
    return selected;
}

// Camera.depthTextureMode of `camera`, read and written through its managed accessors, or, where an IL2CPP build
// stripped those (the game's own code never touched the property), through the engine calls behind them.
struct DepthMode
{
    void* get = nullptr;
    void* set = nullptr;
    int (*getCall)(void*) = nullptr;
    void (*setCall)(void*, int) = nullptr;

    bool Readable() const noexcept { return get || getCall; }
    bool Writable() const noexcept { return set || setCall; }
    bool Read(const Api& api, void* camera, int& mode) const
    {
        if (get) return GetIntOf(api, get, camera, mode);
        if (!getCall || !camera) return false;
        mode = getCall(camera);
        return true;
    }
    bool Write(const Api& api, void* camera, int mode) const
    {
        if (set) {
            void* arguments[] = {&mode};
            void* exception = nullptr;
            api.invoke(set, camera, arguments, &exception);
            return exception == nullptr;
        }
        if (!setCall || !camera) return false;
        setCall(camera, mode);
        return true;
    }
};
DepthMode DepthModeOf(const Api& api, void* cameraClass)
{
    DepthMode mode;
    mode.get = FindMethod(api, cameraClass, "get_depthTextureMode", 0);
    mode.set = FindMethod(api, cameraClass, "set_depthTextureMode", 1);
    if (api.runtime == Runtime::eIl2cpp && api.il2cppResolveIcall) {
        if (!mode.get)
            mode.getCall = reinterpret_cast<int (*)(void*)>(api.il2cppResolveIcall("UnityEngine.Camera::get_depthTextureMode"));
        if (!mode.set)
            mode.setCall = reinterpret_cast<void (*)(void*, int)>(api.il2cppResolveIcall("UnityEngine.Camera::set_depthTextureMode"));
    }
    return mode;
}

// The selected camera's motion vectors and lens.
void MainCamera(const Api& api, const Images& images, CameraChoice chosen, bool wanted, Outcome& out)
{
    out.vectors = false;
    out.depthTextureMode = -1;
    out.lensKnown = false;
    if (!api.objects) { out.vectorsWhy = "no_object_api"; return; }
    void* const cameraClass = EngineClass(api, images, "UnityEngine", "Camera");
    if (!cameraClass) { out.vectorsWhy = "no_camera_class"; return; }
    const DepthMode depthMode = DepthModeOf(api, cameraClass);
    void* const camera = chosen.camera;
    void* previous = gVectorsHandle ? api.handleTarget(gVectorsHandle) : nullptr;
    // The camera a pass changed is not Camera.main any more, or the wish is gone: what was added is taken back. The
    // handle goes first: a camera the game has destroyed since may throw or fault when it is touched, and must not
    // be touched again by the next pass.
    if (gVectorsHandle && (!wanted || previous != camera)) {
        void* const changed = previous;
        api.handleFree(gVectorsHandle);
        gVectorsHandle = 0;
        previous = nullptr;
        out.vectorsWhy = "restored";
        int mode = 0;
        if (changed && depthMode.Read(api, changed, mode) && (mode & kMotionVectors)) depthMode.Write(api, changed, mode & ~kMotionVectors);
    } else out.vectorsWhy = wanted ? "" : "off";
    if (!camera) {
        if (wanted) out.vectorsWhy = chosen.why;
        return;
    }

    // The lens, whatever the wish.
    float fov = 0.0f, nearPlane = 0.0f, farPlane = 0.0f;
    bool orthographic = false;
    if (GetFloatOf(api, FindMethod(api, cameraClass, "get_fieldOfView", 0), camera, fov)
        && GetFloatOf(api, FindMethod(api, cameraClass, "get_nearClipPlane", 0), camera, nearPlane)
        && GetFloatOf(api, FindMethod(api, cameraClass, "get_farClipPlane", 0), camera, farPlane)
        && GetBoolOf(api, FindMethod(api, cameraClass, "get_orthographic", 0), camera, orthographic)) {
        out.lensKnown = true;
        out.fovDegrees = fov;
        out.nearPlane = nearPlane;
        out.farPlane = farPlane;
        out.orthographic = orthographic;
        gProjection.store(orthographic ? Projection::eOrthographic : Projection::ePerspective, std::memory_order_relaxed);
    }

    int mode = 0;
    if (!depthMode.Readable() || !depthMode.Read(api, camera, mode)) {
        if (wanted) out.vectorsWhy = "no_getter";
        return;
    }
    out.depthTextureMode = mode;
    out.vectors = (mode & kMotionVectors) != 0;
    if (!wanted) return;
    if (out.vectors) {
        // On already: the game's own wish (nothing to take back later), or ours from an earlier pass.
        out.vectorsWhy = previous == camera ? "set" : "already";
        return;
    }
    if (!depthMode.Writable()) { out.vectorsWhy = "no_setter"; return; }
    // Secure a reference for restoration before changing an unowned camera.
    if (previous != camera) {
        gVectorsHandle = api.handleNew(camera, 0);
        if (!gVectorsHandle || api.handleTarget(gVectorsHandle) != camera) {
            if (gVectorsHandle) api.handleFree(gVectorsHandle);
            gVectorsHandle = 0;
            out.vectorsWhy = "no_camera_handle";
            return;
        }
    }
    const bool wrote = depthMode.Write(api, camera, mode | kMotionVectors);
    int after = mode;
    out.vectors = wrote && depthMode.Read(api, camera, after) && (after & kMotionVectors);
    out.depthTextureMode = after;
    if (!out.vectors) {
        api.handleFree(gVectorsHandle);
        gVectorsHandle = 0;
        out.vectorsWhy = wrote ? "not_kept" : "exception";
        return;
    }
    // Ours to take back. A camera a pass changed before and the game switched off again is switched on again.
    out.vectorsWhy = previous == camera ? "set_again" : "set";
}

// Only the Unity main thread touches this handle. A quality change can exchange the pipeline asset while
// the scene dimensions stay identical. Never write the previous asset's value into its replacement.
struct UrpLease
{
    Runtime runtime = Runtime::eNone;
    void* domain = nullptr;
    GcHandle handle = 0;
    float original = 0, written = 0;
};
UrpLease gLease;

struct RenderScale
{
    void* type = nullptr;
    void* get = nullptr;
    void* set = nullptr;

    bool BindProperty(const Api& api, const Images& images)
    {
        if (!images.found[kUrpImage]) return false;
        type = api.classFromName(images.found[kUrpImage], "UnityEngine.Rendering.Universal", "UniversalRenderPipelineAsset");
        if (!type || !api.objectClass || !api.methodFlags || !api.returnType
            || !api.handleNew || !api.handleFree || !api.handleTarget) return false;
        get = FindMethod(api, type, "get_renderScale", 0);
        set = FindMethod(api, type, "set_renderScale", 1);
        if (!get || !set) return false;
        constexpr int single = 0x0c, noResult = 0x01;
        uint32_t ignored = 0;
        if ((api.methodFlags(get, &ignored) | api.methodFlags(set, &ignored)) & 0x10u) return false; // static
        const bool mono = api.runtime == Runtime::eMono;
        void* getter = mono ? api.monoSignature(get) : get;
        void* setter = mono ? api.monoSignature(set) : set;
        if (!getter || !setter) return false;
        void* at = nullptr;
        void* parameter = mono ? api.monoParams(setter, &at) : api.il2cppParam(set, 0);
        void* result = api.returnType(getter);
        void* written = api.returnType(setter);
        return parameter && result && written && api.typeCode(parameter) == single && api.typeCode(result) == single
            && api.typeCode(written) == noResult;
    }

    bool Read(const Api& api, void* asset, float& value) const
    {
        return asset && api.objectClass(asset) == type && GetFloatOf(api, get, asset, value)
            && std::isfinite(value) && value > 0.0f;
    }

    bool Write(const Api& api, void* asset, float value, float& actual) const
    {
        void* args[] = {&value};
        void* exception = nullptr;
        api.invoke(set, asset, args, &exception);
        return !exception && Read(api, asset, actual);
    }
};

// Restore only what our last successful setter left there. A new game setting always wins.
bool ReleaseScale(const Api& api, const RenderScale& property, UrpLease& lease)
{
    if (!lease.handle) return true;
    if (lease.runtime != api.runtime || lease.domain != api.domain) return false;
    void* asset = api.handleTarget(lease.handle);
    float value = 0;
    if (asset && !property.Read(api, asset, value)) return false;
    if (asset && value == lease.written && value != lease.original) {
        if (!property.Write(api, asset, lease.original, value) || value != lease.original) return false;
    }
    api.handleFree(lease.handle);
    lease = {};
    return true;
}

// A posted native resize takes effect at the end of a Unity frame. Never apply the camera scale on top
// of a smaller Screen, including when a previous run left it at the exact requested scene size.
const char* ConfigureUrp(const Api& api, const Images& images, void* asset, void* screen,
    UrpTarget want, UrpLease& lease, const UrpStatus& previous, Outcome& out)
{
    auto& state = out.urp;
    state = {};
    state.checked = want;
    void* const image = images.found[kUrpImage];
    if (!image && !lease.handle) return "";
    RenderScale property;
    const bool bound = property.BindProperty(api, images);
    const bool motionOnly = want.scale == 0.0f;
    state.identified = asset && image && (!api.objectClass || !property.type || api.objectClass(asset) == property.type);
    if (lease.handle) {
        if (!bound || lease.runtime != api.runtime || lease.domain != api.domain) return "urp_owner";
        if (!want.width || motionOnly || !state.identified || api.handleTarget(lease.handle) != asset) {
            if (!ReleaseScale(api, property, lease)) return "urp_restore";
        }
    }
    if (!want.width || !state.identified) return "";
    if (motionOnly) {
        state.ready = true;
        return "";
    }
    if (!bound || !screen) return "urp_property";
    if (!want.height || !(want.scale > 0.0f && want.scale <= 1.0f)) return "urp_request";
    if (!GetInt(api, FindMethod(api, screen, "get_width", 0), out.beforeWidth)
        || !GetInt(api, FindMethod(api, screen, "get_height", 0), out.beforeHeight)
        || out.beforeWidth <= 0 || out.beforeHeight <= 0) return "urp_screen";
    if (uint32_t(out.beforeWidth) != want.width || uint32_t(out.beforeHeight) != want.height) {
        if (!ReleaseScale(api, property, lease)) return "urp_restore";
        if (previous.checked == want && (previous.waiting || !strcmp(previous.why, "urp_native_unconfirmed")))
            return "urp_native_unconfirmed";
        if (const char* why = SetResolution(api, screen, want.width, want.height, out); *why) return why;
        state.waiting = true;
        return "urp_wait_native";
    }
    float scale = 0;
    if (!property.Read(api, asset, scale)) return "urp_read";
    if (lease.handle && scale != lease.written) {
        // The game changed this asset in place. Relinquish our claim rather than fighting it on each camera pass.
        api.handleFree(lease.handle);
        lease = {};
        if (scale != want.scale) return "urp_game_scale";
    }
    if (scale != want.scale) {
        if (previous.checked == want && (!strcmp(previous.why, "urp_game_scale") || !strcmp(previous.why, "urp_rejected")))
            return previous.why;
        if (!lease.handle) {
            const GcHandle handle = api.handleNew(asset, 0);
            if (!handle || api.handleTarget(handle) != asset) {
                if (handle) api.handleFree(handle);
                return "urp_handle";
            }
            lease = {api.runtime, api.domain, handle, scale, scale};
        }
        float actual = 0;
        lease.written = want.scale; // retain the expected value if a post-set read fails
        if (!property.Write(api, asset, want.scale, actual) || actual != want.scale) {
            if (actual > 0) lease.written = actual;
            if (!ReleaseScale(api, property, lease)) return "urp_restore";
            return "urp_rejected";
        }
        lease.written = actual;
        if (actual == lease.original) {
            api.handleFree(lease.handle);
            lease = {};
        }
    }
    state.ready = true;
    return "";
}

// Query the effective pipeline. An installed URP package alone says nothing about which renderer is active.
bool Pipeline(const Api& api, const Images& images, void*& asset)
{
    void* const settings = EngineClass(api, images, "UnityEngine.Rendering", "GraphicsSettings");
    const auto read = [&](void* method) {
        if (!method) return false;
        void* exception = nullptr;
        asset = api.invoke(method, nullptr, nullptr, &exception);
        return !exception;
    };
    if (void* current = FindMethod(api, settings, "get_currentRenderPipeline", 0)) return read(current);
    // Some players strip the convenience getter. A per-quality override wins over the project default.
    void* const quality = EngineClass(api, images, "UnityEngine", "QualitySettings");
    if (!read(FindMethod(api, quality, "get_renderPipeline", 0))) return false;
    if (asset) return true;
    void* fallback = FindMethod(api, settings, "get_defaultRenderPipeline", 0);
    return read(fallback ? fallback : FindMethod(api, settings, "get_renderPipelineAsset", 0));
}

// On the main thread. Keep the legacy screen request entirely separate from the URP scene size.
void ApplyDisplay(const Api& api, const Images& images, uint32_t width, uint32_t height, UrpTarget target, Outcome& out)
{
    void* const screen = EngineClass(api, images, "UnityEngine", "Screen");
    void* asset = nullptr;
    const bool known = Pipeline(api, images, asset);
    out.scriptable = known && asset;
    out.builtin = target.width && target.height && !target.urpOnly && known && !asset;
    out.windowed = false;
    const UrpStatus previous = out.urp;
    if (!known && images.found[kUrpImage] && target.width) {
        out.urp = {};
        out.urp.checked = target;
        out.urp.why = "urp_pipeline_unknown";
    } else {
        out.urp.why = ConfigureUrp(api, images, asset, screen, target, gLease, previous, out);
    }
    out.urp.owned = gLease.handle != 0;
    const bool managed = target.width && (out.urp.identified || *out.urp.why);
    if (managed || *out.urp.why) out.why = out.urp.why;
    else if (width && height) out.why = screen ? SetResolution(api, screen, width, height, out) : "no_unity_screen";
    else if (!target.urpOnly && !strcmp(out.why, "windowed")) out.why = "";

    // A scene-event refresh must not erase a windowed refusal. Poll mode on camera
    // passes so a switch to borderless can retry the same quality without a menu toggle.
    if (out.builtin && target.scale > 0 && target.scale < 1 && !managed) {
        if (!width) {
            int mode = -1;
            if (GetInt(api, FindMethod(api, screen, "get_fullScreenMode", 0), mode)) {
                out.mode = mode;
                if (mode == 2 || mode == 3) out.why = "windowed";
            }
        }
        out.windowed = !strcmp(out.why, "windowed");
    }
}

#if defined(SCENEFEED_URP_PAYLOAD)
// Runs only from the posted main-thread callback in the player's own Mono runtime.
// A second assembly of the same name must never substitute for the embedded image.
struct UrpEvents
{
    HMODULE module = nullptr;
    void* domain = nullptr;
    void* method = nullptr;
    void* taaMethod = nullptr;    // UrpEvents.TemporalAa
    bool active = false, taaActive = false;

    void* Load(const Api& api)
    {
        int status = 0;
        void* (*open)(char*, uint32_t, int, int*, int) = nullptr;
        void* (*load)(void*, const char*, int*, int) = nullptr;
        void (*close)(void*) = nullptr;
        if (!Bind(module, "mono_image_open_from_data_full", open)
            || !Bind(module, "mono_assembly_load_from_full", load)
            || !Bind(module, "mono_image_close", close)) return nullptr;
        void* image = open(reinterpret_cast<char*>(const_cast<unsigned char*>(kUrpAssembly)),
            static_cast<uint32_t>(sizeof(kUrpAssembly)), 1, &status, 0);
        if (!image) return nullptr;
        void* assembly = status ? nullptr : load(image, "SceneFeed.Urp.dll", &status, 0);
        const bool exact = !status && assembly && api.monoAssemblyImage(assembly) == image;
        close(image);
        if (!exact) return nullptr;
        void* type = api.classFromName(api.monoAssemblyImage(assembly), "SceneFeed", "UrpEvents");
        taaMethod = FindMethod(api, type, "TemporalAa", 1);
        return FindMethod(api, type, "Reconcile", 2);
    }

    // Off again until a call says that no camera is held.
    void ApplyTaa(const Api& api, int leaveOut, UrpStatus& state)
    {
        if (!taaMethod || (!leaveOut && !taaActive)) { state.taaCameras = 0; return; }
        taaActive = true;
        state.taaCameras = -1;
        void* args[] = {&leaveOut};
        void* error = nullptr;
        void* boxed = api.invoke(taaMethod, nullptr, args, &error);
        if (error || !boxed) return;
        auto* count = static_cast<const int*>(api.unbox(boxed));
        if (!count) return;
        state.taaCameras = *count;
        taaActive = leaveOut || *count != 0;
    }

    void Apply(const Api& api, const UrpTarget& target, UrpStatus& state)
    {
        if (api.runtime != Runtime::eMono) return;
        const bool verified = target.width && state.checked == target && state.identified && state.ready;
        int motion = verified && gWantVectors.load(std::memory_order_acquire) ? 1 : 0;
        int canvas = verified && target.nativeCanvas && target.scale > 0.0f && target.scale < 1.0f ? 1 : 0;
        const int taa = verified && target.dropTaa ? 1 : 0;
        if (!active && !motion && !canvas && !taa) {
            state.bridge = state.taaCameras = 0;
            state.bridgeActive = false;
            return;
        }
        const HMODULE mono = MonoModule();
        if (domain != api.domain || module != mono) {
            *this = {};
            if (!mono || !api.domain || (!motion && !canvas && !taa)) return;
            module = mono;
            domain = api.domain;
            method = Load(api);
        }
        if (!method) { state.bridge = 64; return; }
        // If a call fails, keep trying to relinquish any resources it might own.
        state.bridgeActive = active = true;
        ApplyTaa(api, taa, state);
        state.bridge = 128;
        void* args[] = {&motion, &canvas};
        void* error = nullptr;
        void* boxed = api.invoke(method, nullptr, args, &error);
        if (error || !boxed) return;
        auto* code = static_cast<const int*>(api.unbox(boxed));
        if (!code) return;
        state.bridge = *code;
        state.bridgeActive = active = motion || canvas || taaActive || (*code & (16 | 32));
    }
};
UrpEvents gBridge;
#endif

void Call(uint32_t width, uint32_t height, bool event, bool cameraOnly, UrpTarget target, Outcome& out)
{
    Api api;
    const char* missing = nullptr;
    if (const HMODULE mono = MonoModule()) {
        if (!LoadMono(mono, api)) missing = "runtime_exports";
    } else if (const HMODULE il2cpp = GetModuleHandleW(kIl2cppModule)) {
        if (!LoadIl2cpp(il2cpp, api)) missing = "runtime_exports";
    } else missing = "no_runtime";
    if (missing) {
        out.urp.checked = target;
        out.urp.ready = out.urp.waiting = false;
        out.urp.why = missing;
        if (!cameraOnly) {
            out.why = width ? missing : "";
            out.eventWhy = missing;
        }
        out.vectorsWhy = missing;
        return;
    }
    api.attach(api.domain);
    const Images images = EngineImages(api);
    if (!cameraOnly || target.width || out.builtin || gLease.handle) ApplyDisplay(api, images, width, height, target, out);
    const CameraChoice chosen = SelectCamera(api, images, out.builtin);
    const bool follow = cameraOnly && out.event && (out.untaggedCamera || chosen.untagged)
        && api.objects && (!chosen.camera || !gCameraHandle || api.handleTarget(gCameraHandle) != chosen.camera);
    if (!cameraOnly || follow) {
        out.eventWhy = SceneEventOn(api, images, (event || follow) && !out.scriptable, chosen, out.event);
        if (out.scriptable) out.eventWhy = "scriptable_pipeline";
    }
    out.untaggedCamera = chosen.untagged;
    MainCamera(api, images, chosen, gWantVectors.load(std::memory_order_acquire), out);
    if (strcmp(gSelectionLogged, chosen.why)) {
        gSelectionLogged = chosen.why;
        Log(L"camera selection=%hs builtin=%d scene_event=%d", chosen.why, out.builtin, out.event);
    }
#if defined(SCENEFEED_URP_PAYLOAD)
    gBridge.Apply(api, target, out.urp);
#endif
}

// A fault inside the game's runtime ends the ask, not the game. Nothing here needs unwinding.
void CallGuarded(uint32_t width, uint32_t height, bool event, bool cameraOnly, UrpTarget target, Outcome& out)
{
    // The main camera's step comes last: a fault before it has set its word is the earlier steps'.
    out.vectorsWhy = "";
    __try {
        Call(width, height, event, cameraOnly, target, out);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out.urp.checked = target;
        out.urp.waiting = false;
        out.urp.ready = false;
        out.urp.why = "urp_fault";
        out.urp.owned = gLease.handle != 0;
        const bool earlier = !cameraOnly && (!out.eventWhy || !*out.eventWhy);
        if (earlier) {
            if (width) out.why = "fault";
            out.eventWhy = "fault";
        }
        out.vectorsWhy = "fault";
        out.vectors = false;
        out.lensKnown = false;
    }
}

// Under gMutex.
void UnhookLocked() noexcept
{
    if (gHook) UnhookWindowsHookEx(gHook);
    gHook = nullptr;
    gThread = 0;
    gPending = false;
}

LRESULT CALLBACK GetMessageHook(int code, WPARAM wParam, LPARAM lParam) noexcept
{
    HHOOK hook = nullptr;
    bool ours = false, event = false, cameraOnly = false;
    uint32_t width = 0, height = 0;
    Outcome outcome{};
    UrpTarget target;
    HWND window = nullptr;
    {
        std::lock_guard lock(gMutex);
        hook = gHook;
        MSG* message = reinterpret_cast<MSG*>(lParam);
        if (code == HC_ACTION && wParam == PM_REMOVE && message && gMessage && message->message == gMessage && gPending) {
            message->message = WM_NULL;   // the game's window sees nothing of it
            ours = true;
            width = gWidth;
            height = gHeight;
            event = gEvent;
            cameraOnly = gCameraOnly;
            window = message->hwnd;
            target = gDesired;
            if (target != gPostedTarget) width = height = 0; // cancelled or superseded
            gPending = false;
            gRunning = true;
            // The main camera's pass alone keeps what the last full pass said of the resolution and the scene event.
            if (cameraOnly) outcome = gOutcome;
            else outcome.urp = gOutcome.urp;
        }
    }
    const LRESULT result = CallNextHookEx(hook, code, wParam, lParam);
    if (!ours) return result;

    // Nothing held across the call.
    if (!cameraOnly) {
        outcome.width = width;
        outcome.height = height;
        outcome.event = gCameraHandle != 0;
    }
    const UrpStatus previous = outcome.urp;
    RECT client{};
    if (target.width && (!GetClientRect(window, &client) || client.right != LONG(target.width)
        || client.bottom != LONG(target.height))) {
        target = {};
        width = height = 0;
    }
    CallGuarded(width, height, event, cameraOnly, target, outcome);
    bool release = false;
    {
        std::lock_guard lock(gMutex);
        outcome.asks = gOutcome.asks;
        outcome.calls = gOutcome.calls + (!cameraOnly && width && !*outcome.why ? 1u : 0u);
        gOutcome = outcome;
        gCheckedAt = GetTickCount64();
        release = target.width && !gDesired.width && (outcome.urp.owned || outcome.urp.bridgeActive);
        gRunning = false;
        UnhookLocked();
    }
    if (release) AskCamera(window);
    if ((outcome.urp.identified || previous.owned || (target.width && *outcome.urp.why))
        && (previous.checked != target || previous.ready != outcome.urp.ready || previous.owned != outcome.urp.owned
            || strcmp(previous.why, outcome.urp.why))) {
        Log(L"URP scene scale: Screen=%dx%d output=%ux%u renderScale=%.6f ready=%d owned=%d result=%hs",
            outcome.beforeWidth, outcome.beforeHeight, target.width, target.height, double(target.scale),
            outcome.urp.ready, outcome.urp.owned, *outcome.urp.why ? outcome.urp.why : !target.width ? "released"
                : target.scale > 0.0f ? "verified" : "left_to_the_game");
    }
    if (outcome.urp.taaCameras != previous.taaCameras)
        Log(L"URP temporal anti-aliasing: %hs", outcome.urp.taaCameras < 0 ? "could not be changed (a stripped or unknown URP)"
            : outcome.urp.taaCameras ? "off on the game's cameras while DLSS takes its place" : "the game's own again");
    if (outcome.urp.bridge != previous.bridge || (outcome.urp.bridge && previous.checked != target)) {
        const unsigned flags = static_cast<unsigned>(outcome.urp.bridge);
        Log(L"URP inputs: motion_request=%u queued=%u no_camera=%u unsupported=%u errors=0x%X "
            L"canvas_promoted=%u already_overlay=%u excluded=%u",
            flags & 1u, (flags >> 1) & 1u, (flags >> 2) & 1u, (flags >> 3) & 1u, flags & 0xf0u,
            (flags >> 8) & 255u, (flags >> 16) & 255u, flags >> 24);
    }
    if (!cameraOnly) {
        if (width && !(target.width && (outcome.urp.identified || *outcome.urp.why)))
            Log(L"Screen.SetResolution(%u, %u, mode %d) on the main thread (thread %lu): %hs; Screen was %dx%d", width, height,
                outcome.mode, GetCurrentThreadId(), *outcome.why ? outcome.why : "called", outcome.beforeWidth, outcome.beforeHeight);
        Log(L"scene event %hs on the main thread (thread %lu): %hs; %llu events so far",
            !event ? "off" : outcome.untaggedCamera ? "on untagged camera" : "on Camera.main",
            GetCurrentThreadId(), outcome.eventWhy, static_cast<unsigned long long>(gEvents.load(std::memory_order_relaxed)));
    }
    // The main camera is looked at every few seconds (floor.1): a line only for what changed since the pass before.
    const float fov = outcome.lensKnown ? outcome.fovDegrees : -1.0f;
    if (strcmp(outcome.vectorsWhy, gVectorsLogged) || (fov > gFovLogged ? fov - gFovLogged : gFovLogged - fov) > 0.5f) {
        gVectorsLogged = outcome.vectorsWhy;
        gFovLogged = fov;
        Log(L"main camera on the main thread (thread %lu): motion vectors %hs (%hs), depthTextureMode=%d | lens %hs: field of "
            L"view %.2f deg, planes %.4f to %.1f, orthographic=%d", GetCurrentThreadId(), outcome.vectors ? "requested" : "off",
            *outcome.vectorsWhy ? outcome.vectorsWhy : "-", outcome.depthTextureMode, outcome.lensKnown ? "read" : "not read",
            double(outcome.fovDegrees), double(outcome.nearPlane), double(outcome.farPlane), outcome.orthographic);
    }
    return result;
}
}

const char* RuntimeName(Runtime runtime) noexcept
{
    return runtime == Runtime::eMono ? "mono" : runtime == Runtime::eIl2cpp ? "il2cpp" : "none";
}

Projection MainCameraProjection() noexcept
{
    return gProjection.load(std::memory_order_relaxed);
}

Runtime Detect() noexcept
{
    if (MonoModule()) return Runtime::eMono;
    if (GetModuleHandleW(kIl2cppModule)) return Runtime::eIl2cpp;
    return Runtime::eNone;
}

namespace
{
// Posts an ask to the main thread of `window`: Ask's, or AskCamera's (`cameraOnly`: width, height and event unused).
bool Post(HWND window, uint32_t width, uint32_t height, bool event, bool cameraOnly) noexcept
{
    if (!window) return false;
    if (!width || !height) width = height = 0;
    const Runtime runtime = Detect();
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    std::lock_guard lock(gMutex);
    const auto refuse = [&](const char* why) {
        if (cameraOnly) { gOutcome.vectorsWhy = why; return false; }
        if (width) gOutcome.why = why;
        gOutcome.eventWhy = why;
        return false;
    };
    if (runtime == Runtime::eNone) return refuse("no_runtime");
    if (!thread) return refuse("no_window_thread");
    if (gPending || gRunning) return false;
    if (!gMessage) gMessage = RegisterWindowMessageW(L"RTXMFG.SceneFeed.UnityResolution");
    if (!gMessage) return refuse("no_message");
    if (gHook && gThread != thread) UnhookLocked();
    if (!gHook) {
        gHook = SetWindowsHookExW(WH_GETMESSAGE, &GetMessageHook, nullptr, thread);
        gThread = gHook ? thread : 0;
    }
    if (!gHook) return refuse("hook_refused");
    gWidth = width;
    gHeight = height;
    gPostedTarget = gDesired;
    gEvent = event;
    gCameraOnly = cameraOnly;
    gPending = true;
    gPostedMs = GetTickCount64();
    if (!PostMessageW(window, gMessage, 0, 0)) {
        UnhookLocked();
        return refuse("post_failed");
    }
    // The main camera's pass comes every few seconds and is not news: nothing counted, nothing logged here.
    if (cameraOnly) return true;
    ++gOutcome.asks;
    gOutcome.width = width;
    gOutcome.height = height;
    if (width) gOutcome.why = "asking";
    gOutcome.eventWhy = "asking";
    if (width)
        Log(L"asking the main thread (thread %lu, %hs) for %ux%u, scene event %hs", thread, RuntimeName(runtime), width, height,
            event ? "on" : "off");
    else Log(L"asking the main thread (thread %lu, %hs) for the scene event %hs", thread, RuntimeName(runtime), event ? "on" : "off");
    return true;
}
}

bool Ask(HWND window, uint32_t width, uint32_t height, bool event) noexcept
{
    return Post(window, width, height, event, false);
}

bool AskCamera(HWND window) noexcept
{
    return Post(window, 0, 0, false, true);
}

bool WantUrp(UrpTarget target) noexcept
{
    std::lock_guard lock(gMutex);
    const bool changed = gDesired != target;
    gDesired = target;
    if (gRunning || gPending) return false;
    if (!target.width) return (gOutcome.urp.owned || gOutcome.urp.bridgeActive) && (changed || GetTickCount64() - gCheckedAt >= 250);
    // Behind the bridge every Unity game has a target, URP or not: one its window never matches is not asked every frame.
    if (!changed && target.urpOnly && gOutcome.urp.checked != target) return GetTickCount64() - gCheckedAt >= 250;
    if (changed || gOutcome.urp.checked != target) return true;
    return gOutcome.urp.waiting && GetTickCount64() - gCheckedAt >= 250;
}

void ReleaseUrp(HWND window) noexcept
{
    {
        std::lock_guard lock(gMutex);
        const bool changed = gDesired.width != 0;
        gDesired = {};
        gOutcome.urp.ready = false;
        if ((!gOutcome.urp.owned && !gOutcome.urp.bridgeActive) || gRunning || gPending) return;
        if (!changed && GetTickCount64() - gCheckedAt < 1000) return;
    }
    AskCamera(window);
}

bool Busy() noexcept
{
    std::lock_guard lock(gMutex);
    if (gRunning) return true;
    if (!gPending) return false;
    if (GetTickCount64() - gPostedMs < kAskTimeoutMs) return true;
    const bool cameraOnly = gCameraOnly;
    UnhookLocked();
    if (cameraOnly) gOutcome.vectorsWhy = "no_message_loop";
    else {
        if (gOutcome.width) gOutcome.why = "no_message_loop";
        gOutcome.eventWhy = "no_message_loop";
    }
    Log(L"the main thread did not take the ask within %llu ms: given up", static_cast<unsigned long long>(kAskTimeoutMs));
    return false;
}

void WantVectors(bool wanted) noexcept
{
    gWantVectors.store(wanted, std::memory_order_release);
}

void SetSceneDone(SceneDone done) noexcept
{
    gSceneDone.store(done, std::memory_order_release);
}

uint64_t Events() noexcept
{
    return gEvents.load(std::memory_order_relaxed);
}

uint64_t SceneCameras() noexcept
{
    return gSceneCameras.load(std::memory_order_relaxed);
}

Outcome Last() noexcept
{
    std::lock_guard lock(gMutex);
    return gOutcome;
}
}
