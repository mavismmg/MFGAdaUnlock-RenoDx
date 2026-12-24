// SPDX-License-Identifier: MIT
// 32-bit games: the game's side of the helper (link.h), as a swap chain the bridge presents to (bridge_back.cpp).
#include "chain32.h"
#include "input32.h"
#include "link.h"
#include "overlay_native.h"
#include "scene_feed/bridge_back.h"
#include "scene_feed/live_bridge.h"
#include "scene_feed/live_host.h"
#include "scene_feed/vulkan_front.h"
#include "scene_feed/vulkan_observer.h"
#include "single_module.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace scene_feed::game32
{
namespace
{
using Microsoft::WRL::ComPtr;
using bridge::Log;

constexpr DWORD kPresentMs = 5000, kChainMs = 20000, kSpaceMs = 5000;
constexpr uint32_t kReportPresents = 600;
constexpr uint32_t kIdlePresents = 240;     // a capture texture nobody named for this long is let go

// ---------------------------------------------------------------- the helper's process
class Host
{
public:
    enum class State { eNone, eWarming, eReady, eFailed };

    void Launch(const LUID& adapter) noexcept
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::eNone) return;
        state_ = State::eFailed;
        const char* step = Start();
        if (*step) { Log(L"the 64-bit helper could not be started: %hs (%u)", step, unsigned(GetLastError())); return; }
        static_assert(sizeof(adapter) == sizeof(shared_->luid));
        memcpy(shared_->luid, &adapter, sizeof(adapter));
        shared_->ask = Ask::eWarm;
        started_ = GetTickCount64();
        state_ = State::eWarming;
        SetEvent(ask_);
    }
    State Look() noexcept
    {
        std::lock_guard lock(mutex_);
        if (state_ == State::eWarming) {
            if (WaitForSingleObject(answer_, 0) == WAIT_OBJECT_0) {
                if (shared_->result >= 0) {
                    state_ = State::eReady;
                    Log(L"the 64-bit helper is ready after %llu ms", GetTickCount64() - started_);
                } else {
                    shared_->why[sizeof(shared_->why) - 1] = 0;
                    Log(L"the 64-bit helper cannot serve this game: %hs 0x%08X", shared_->why, unsigned(shared_->result));
                    if (!strncmp(shared_->why, "no_folder", 9) || !strncmp(shared_->why, "missing_", 8))
                        Log(L"NVIDIA's Streamline files are not there: close the game and open MFGUnlock-Helper64\\MFGUnlockHelper64.exe to install them");
                    End();
                }
            } else if (Gone() || GetTickCount64() - started_ > 120000) {
                Log(L"the 64-bit helper ended before it was ready");
                End();
            }
        } else if (state_ == State::eReady && Gone()) {
            Log(L"the 64-bit helper has gone");
            End();
        }
        return state_;
    }
    // One request. `fill` writes what it needs, `read` takes the answer.
    template<class Fill, class Read> HRESULT Call(Ask ask, DWORD milliseconds, Fill&& fill, Read&& read) noexcept
    {
        std::lock_guard lock(mutex_);
        if (state_ != State::eReady) return DXGI_ERROR_DEVICE_REMOVED;
        fill(*shared_);
        shared_->ask = ask;
        SetEvent(ask_);
        if (!Answered(milliseconds)) {
            Log(L"the 64-bit helper %ls (request %u)", Gone() ? L"has gone" : L"does not answer", unsigned(ask));
            End();
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        const HRESULT result = shared_->result;
        read(*shared_);
        return result;
    }
    // A handle of ours, as the helper's.
    uint64_t Give(HANDLE handle) noexcept
    {
        std::lock_guard lock(mutex_);
        HANDLE theirs = nullptr;
        if (!process_ || !DuplicateHandle(GetCurrentProcess(), handle, process_, &theirs, 0, FALSE, DUPLICATE_SAME_ACCESS)) return 0;
        return uint64_t(reinterpret_cast<uintptr_t>(theirs));
    }

private:
    const char* Start() noexcept
    {
        try {
            wchar_t path[MAX_PATH * 4]{};
            const DWORD length = GetModuleFileNameW(single_module::Self(), path, DWORD(std::size(path)));
            if (!length || length >= std::size(path)) return "path";
            std::wstring folder(path, length);
            folder.resize(folder.find_last_of(L"\\/") + 1);
            folder += L"MFGUnlock-Helper64";
            const std::wstring exe = folder + L"\\MFGUnlockHelper64.exe";
            if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) return "helper_missing";

            SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
            const HANDLE map = CreateFileMappingW(INVALID_HANDLE_VALUE, &inherit, PAGE_READWRITE, 0, sizeof(Shared), nullptr);
            shared_ = map ? static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared))) : nullptr;
            ask_ = CreateEventW(&inherit, FALSE, FALSE, nullptr);
            answer_ = CreateEventW(&inherit, FALSE, FALSE, nullptr);
            HANDLE self = nullptr;
            DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0);
            if (!shared_ || !ask_ || !answer_ || !self) return "shared_memory";
            *shared_ = Shared{};
            shared_->version = kVersion;
            shared_->size = sizeof(Shared);

            // Only these four go to the helper.
            HANDLE handles[] = {map, ask_, answer_, self};
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
            std::vector<char> storage(size);
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof(startup);
            startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
            if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)
                || !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr))
                return "handle_list";
            std::wstring command = L"\"" + exe + L"\"";
            for (const HANDLE handle : handles) command += L" " + std::to_wstring(uint32_t(reinterpret_cast<uintptr_t>(handle)));
            PROCESS_INFORMATION made{};
            const BOOL created = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, TRUE,
                EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, folder.c_str(), &startup.StartupInfo, &made);
            const DWORD error = GetLastError();
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            CloseHandle(self);
            CloseHandle(map);
            if (!created) { SetLastError(error); return "create_process"; }
            CloseHandle(made.hThread);
            process_ = made.hProcess;
            return "";
        } catch (...) { return "exception"; }
    }
    bool Gone() const noexcept { return !process_ || WaitForSingleObject(process_, 0) == WAIT_OBJECT_0; }
    // The helper presents on the game's window, and DXGI may send that window messages meanwhile: a thread that owns it
    // has to answer them while it waits, or both would stand still.
    bool Answered(DWORD milliseconds) noexcept
    {
        const HANDLE handles[] = {answer_, process_};
        const ULONGLONG until = GetTickCount64() + milliseconds;
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            if (now >= until) return false;
            const DWORD got = MsgWaitForMultipleObjectsEx(2, handles, DWORD(until - now), QS_SENDMESSAGE, 0);
            if (got == WAIT_OBJECT_0) return true;
            if (got != WAIT_OBJECT_0 + 2) return false;
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
    }
    void End() noexcept
    {
        state_ = State::eFailed;
        input::Block(0);
        vulkan_observer::SetJitter(false);
        if (!process_) return;
        // Ours, started above, and of no more use: a helper that hangs must not keep the game's window.
        if (WaitForSingleObject(process_, 0) != WAIT_OBJECT_0) {
            TerminateProcess(process_, 1);
            WaitForSingleObject(process_, 2000);
        }
        CloseHandle(process_);
        process_ = nullptr;
    }

    std::recursive_mutex mutex_;
    State state_ = State::eNone;
    ULONGLONG started_ = 0;
    HANDLE process_ = nullptr, ask_ = nullptr, answer_ = nullptr;
    Shared* shared_ = nullptr;
};
Host& TheHost() noexcept
{
    static Host* const host = new Host;     // never torn down: a game's last calls come from its exit
    return *host;
}

// ---------------------------------------------------------------- the chain
class Chain32 final : public IDXGISwapChain4
{
public:
    HRESULT Make(IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc) noexcept
    {
        HRESULT hr = queue->QueryInterface(IID_PPV_ARGS(&queue_));
        if (SUCCEEDED(hr)) hr = queue_->GetDevice(IID_PPV_ARGS(&device_));
        if (FAILED(hr)) return hr;
        window_ = window;
        desc_ = desc;
        desc_.BufferCount = kBuffers;
        uint64_t drawn = 0, shown = 0;
        hr = MakeFence(drawn_, drawn);
        if (SUCCEEDED(hr)) hr = MakeFence(shown_, shown);
        if (SUCCEEDED(hr)) hr = MakeBuffers(desc_);
        if (FAILED(hr)) return hr;
        hr = Chain(Ask::eOpen, drawn, shown);
        if (SUCCEEDED(hr)) input::Watch(window_);
        return hr;
    }

    // IUnknown
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        for (const IID& mine : {__uuidof(IUnknown), __uuidof(IDXGIObject), __uuidof(IDXGIDeviceSubObject), __uuidof(IDXGISwapChain),
                 __uuidof(IDXGISwapChain1), __uuidof(IDXGISwapChain2), __uuidof(IDXGISwapChain3), __uuidof(IDXGISwapChain4)})
            if (iid == mine) { AddRef(); *out = static_cast<IDXGISwapChain4*>(this); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG left = --references_; if (!left) delete this; return left; }

    // What bridge_back.cpp and vulkan_front.cpp call.
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override
    {
        const uint64_t number = number_ + 1;
        HRESULT hr = queue_->Signal(drawn_.Get(), number);
        if (FAILED(hr)) return hr;
        number_ = number;
        live::SceneCapture scene{};
        bridge::Capture(scene);
        hr = TheHost().Call(Ask::ePresent, kPresentMs, [&](Shared& to) {
            Frame& frame = to.frame;
            frame = Frame{};
            frame.number = number;
            frame.buffer = current_;
            frame.sync = sync;
            frame.flags = flags;
            Fill(frame, scene);
            to.inputs = input::Take(to.input);
            // What this side found of the scene: the helper's log says only what reached it.
            if (number_ % kReportPresents == 0) {
                char text[512]{};
                vulkan_front::Describe(text, sizeof(text));
                Log(L"scene sent=%d %hs", scene.depth != nullptr, text);
            }
        }, [](const Shared& from) {
            input::Block(from.blocked);
            vulkan_observer::SetJitter(from.jitter != 0);
        });
        // Whatever this queue does next (the bridge's `released`, the next copy into this buffer) comes after the helper's
        // work with this frame. Where there is no helper any more nobody else would raise it.
        if (hr == DXGI_ERROR_DEVICE_REMOVED) shown_->Signal(number);
        queue_->Wait(shown_.Get(), number);
        current_ = (current_ + 1) % kBuffers;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID iid, void** out) override
    {
        return index < kBuffers && buffers_[index] ? buffers_[index]->QueryInterface(iid, out) : DXGI_ERROR_INVALID_CALL;
    }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return current_; }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override
    {
        if (!desc) return E_POINTER;
        *desc = desc_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override
    {
        DXGI_SWAP_CHAIN_DESC1 asked = desc_;
        asked.Width = width;
        asked.Height = height;
        if (format != DXGI_FORMAT_UNKNOWN) asked.Format = format;
        asked.Flags = flags;
        HRESULT hr = MakeBuffers(asked);
        if (FAILED(hr)) return hr;
        desc_ = asked;
        textures_.clear();              // the helper forgets every one with its old buffers
        current_ = 0;
        return Chain(Ask::eResize, 0, 0);
    }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE space, UINT* support) override
    {
        if (!support) return E_POINTER;
        return TheHost().Call(Ask::eCheckSpace, kSpaceMs, [&](Shared& to) { to.space = uint32_t(space); to.support = 0; },
            [&](const Shared& from) { *support = from.support; });
    }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override
    {
        return TheHost().Call(Ask::eSetSpace, kSpaceMs, [&](Shared& to) { to.space = uint32_t(space); }, [](const Shared&) {});
    }
    HRESULT STDMETHODCALLTYPE SetHDRMetaData(DXGI_HDR_METADATA_TYPE type, UINT size, void* data) override
    {
        if (size > sizeof(Shared::hdr) || (size && !data)) return E_INVALIDARG;
        return TheHost().Call(Ask::eHdr, kSpaceMs, [&](Shared& to) { to.hdrType = uint32_t(type); if (size) memcpy(to.hdr, data, size); }, [](const Shared&) {});
    }

    // Nobody here calls these.
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return DXGI_ERROR_NOT_FOUND; }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) override { return queue_->QueryInterface(iid, out); }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL, IDXGIOutput*) override { return DXGI_ERROR_NOT_CURRENTLY_AVAILABLE; }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* full, IDXGIOutput** output) override
    {
        if (full) *full = FALSE;
        if (output) *output = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override { return count ? (*count = UINT(number_), S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override { return window ? (*window = window_, S_OK) : E_POINTER; }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Present1(UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS*) override { return Present(sync, flags); }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT*, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override { return E_NOTIMPL; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*) override { return E_NOTIMPL; }

private:
    ~Chain32()
    {
        if (opened_) TheHost().Call(Ask::eClose, kChainMs, [](Shared&) {}, [](const Shared&) {});
    }
    uint64_t Share(ID3D12DeviceChild* object) noexcept
    {
        HANDLE mine = nullptr;
        if (FAILED(device_->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &mine))) return 0;
        const uint64_t theirs = TheHost().Give(mine);
        CloseHandle(mine);
        return theirs;
    }
    HRESULT MakeFence(ComPtr<ID3D12Fence>& fence, uint64_t& handle) noexcept
    {
        const HRESULT hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence));
        if (FAILED(hr)) return hr;
        handle = Share(fence.Get());
        return handle ? S_OK : E_FAIL;
    }
    HRESULT MakeBuffers(const DXGI_SWAP_CHAIN_DESC1& desc) noexcept
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC texture{};
        texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture.Width = desc.Width;
        texture.Height = desc.Height;
        texture.DepthOrArraySize = texture.MipLevels = 1;
        texture.Format = desc.Format;
        texture.SampleDesc.Count = 1;
        texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        std::array<ComPtr<ID3D12Resource>, kBuffers> made;
        for (auto& buffer : made)
            if (const HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &texture, D3D12_RESOURCE_STATE_COMMON, nullptr,
                    IID_PPV_ARGS(&buffer)); FAILED(hr)) return hr;
        buffers_ = std::move(made);
        return S_OK;
    }
    HRESULT Chain(Ask ask, uint64_t drawn, uint64_t shown) noexcept
    {
        uint64_t handles[kBuffers]{};
        for (uint32_t i = 0; i < kBuffers; ++i)
            if (!(handles[i] = Share(buffers_[i].Get()))) return E_FAIL;
        const HRESULT hr = TheHost().Call(ask, kChainMs, [&](Shared& to) {
            to.chain = game32::Chain{};
            to.chain.window = uint64_t(reinterpret_cast<uintptr_t>(window_));
            to.chain.width = desc_.Width;
            to.chain.height = desc_.Height;
            to.chain.format = uint32_t(desc_.Format);
            std::copy(std::begin(handles), std::end(handles), to.chain.buffers);
            to.chain.drawn = drawn;
            to.chain.shown = shown;
        }, [&](const Shared& from) {
            if (from.result < 0) Log(L"the 64-bit helper's chain failed at %.90hs 0x%08X", from.why, unsigned(from.result));
        });
        if (SUCCEEDED(hr)) opened_ = true;
        return hr;
    }

    struct Known { ComPtr<ID3D12Resource> resource; uint32_t id = 0; uint64_t used = 0; };
    void Name(Texture& to, ID3D12Resource* resource) noexcept
    {
        if (!resource) return;
        for (Known& known : textures_)
            if (known.resource.Get() == resource) { known.used = number_; to.id = known.id; return; }
        const uint64_t handle = Share(resource);
        if (!handle) return;
        try { textures_.push_back({resource, ++ids_, number_}); } catch (...) { return; }
        to.handle = handle;
        to.id = ids_;
    }
    void Fill(Frame& frame, const live::SceneCapture& scene) noexcept
    {
        Name(frame.depth, scene.depth);
        frame.depth.format = uint32_t(scene.depthRead);
        frame.depth.width = scene.depthWidth;
        frame.depth.height = scene.depthHeight;
        frame.depth.fresh = scene.depthFresh;
        frame.depth.draws = scene.depthDraws;
        frame.depth.key = scene.depthKey;
        Name(frame.velocity, scene.velocity);
        frame.velocity.format = uint32_t(scene.velocityFormat);
        frame.velocity.width = scene.velocityWidth;
        frame.velocity.height = scene.velocityHeight;
        frame.velocity.fresh = scene.velocityFresh;
        frame.velocity.draws = scene.velocityDraws;
        frame.velocity.key = scene.velocityKey;
        frame.reversedKnown = scene.reversedKnown;
        frame.reversed = scene.reversed;
        frame.depthTargets = scene.depthTargets;
        frame.velocityCandidates = scene.velocityCandidates;
        frame.gameInput = scene.gameInput;
        frame.jitterDeclared = scene.jitterDeclared;
        frame.gameReset = scene.gameReset;
        frame.scaleX = scene.gameScaleX;
        frame.scaleY = scene.gameScaleY;
        frame.jitterX = scene.jitterDeclared ? scene.gameJitterX : scene.jitterX;
        frame.jitterY = scene.jitterDeclared ? scene.gameJitterY : scene.jitterY;
        frame.jittered = scene.jitterMixed ? 2 : scene.jittered ? 1 : 0;
        std::erase_if(textures_, [&](const Known& known) {
            if (known.used + kIdlePresents > number_ || frame.drops == kDrops) return false;
            frame.drop[frame.drops++] = known.id;
            return true;
        });
    }

    std::atomic<ULONG> references_{1};
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Device> device_;
    HWND window_ = nullptr;
    DXGI_SWAP_CHAIN_DESC1 desc_{};
    std::array<ComPtr<ID3D12Resource>, kBuffers> buffers_;
    ComPtr<ID3D12Fence> drawn_, shown_;
    uint64_t number_ = 0;
    uint32_t current_ = 0, ids_ = 0;
    bool opened_ = false;
    std::vector<Known> textures_;
};
}

void Launch(const LUID& adapter) noexcept { TheHost().Launch(adapter); }
bool Ready() noexcept { return TheHost().Look() == Host::State::eReady; }
bool Failed() noexcept { return TheHost().Look() == Host::State::eFailed; }
}

namespace scene_feed::live_host
{
HRESULT CreatePresentChain(IDXGIFactory2*, IUnknown* queue, HWND window, const DXGI_SWAP_CHAIN_DESC1& desc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGISwapChain1** chain) noexcept
{
    *chain = nullptr;
    auto* const made = new (std::nothrow) game32::Chain32;
    if (!made) return E_OUTOFMEMORY;
    const HRESULT hr = made->Make(queue, window, desc);
    if (FAILED(hr)) { made->Release(); return hr; }
    *chain = made;
    return S_OK;
}
}
