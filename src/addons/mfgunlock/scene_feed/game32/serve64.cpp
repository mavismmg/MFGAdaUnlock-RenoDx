// SPDX-License-Identifier: MIT
// 32-bit games: the 64-bit helper's side (link.h): a front of the bridge whose images come from the game's process.
#include "link.h"
#include "../feed_host.hpp"
#include "scene_feed/bridge_back.h"
#include "scene_feed/live.h"
#include "scene_feed/vulkan_front.h"
#include "single_module.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <string>

namespace scene_feed::game32
{
namespace
{
using Microsoft::WRL::ComPtr;
using bridge::Log;
using live_policy::Seat;

HANDLE Handle(uint64_t value) noexcept { return reinterpret_cast<HANDLE>(static_cast<uintptr_t>(value)); }

class Remote final : private bridge::Back
{
public:
    ~Remote()
    {
        // The game's fences are only waited for on the GPU: one it will never raise again must not hold this queue.
        if (sharedFence12_) sharedFence12_->Signal(UINT64_MAX - 1);
        ReleaseBack();
        for (auto& texture : textures_) texture = {};
        Withdraw();
        if (claimed_) bridge::Unclaim();
    }
    bool Warm(const LUID& adapter, Seat seat, const char*& why)
    {
        if (!bridge::Claim()) return Failed(why, "second_bridge", E_FAIL);
        claimed_ = true;
        seat_ = seat;
        const HMODULE dxgi = single_module::LoadSystemModule(L"dxgi.dll");
        using FactoryFn = HRESULT(WINAPI*)(UINT, REFIID, void**);
        const auto create = dxgi ? reinterpret_cast<FactoryFn>(GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = create ? create(0, IID_PPV_ARGS(&factory)) : E_NOINTERFACE;
        if (FAILED(hr) || !factory) return Failed(why, "factory", hr);
        factory_ = factory;
        hr = factory->EnumAdapterByLuid(adapter, IID_PPV_ARGS(&adapter_));
        if (FAILED(hr) || !adapter_) return Failed(why, "adapter", hr);
        return MakeDevice(adapter, why) && MakeLists(why);
    }
    bool Open(const Chain& chain, const char*& why)
    {
        window_ = static_cast<HWND>(Handle(chain.window));
        if (!Take(chain.drawn, sharedFence12_) || !Take(chain.shown, shown_)) return Failed(why, "fences", E_FAIL);
        if (!Describe(chain, why)) return false;
        if (!MakePresentChain(why)) return false;
        Log(L"chain for the 32-bit game's window %p: %ux%u format=%u tearing=%d", static_cast<void*>(window_), outputWidth_, outputHeight_,
            unsigned(innerFormat_), int(tearing_));
        return true;
    }
    bool Resize(const Chain& chain, const char*& why)
    {
        if (!Drain()) return Failed(why, "busy", DXGI_ERROR_WAS_STILL_DRAWING);
        for (auto& texture : textures_) texture = {};
        retired_.clear();
        scene_ = live::SceneCapture{};
        if (!Describe(chain, why)) return false;
        DecideOutput();
        const HRESULT hr = inner_->ResizeBuffers(0, outputWidth_, outputHeight_, presentFormat_, innerFlags_);
        if (FAILED(hr)) return Failed(why, "present_resize", hr);
        copyReady_ = InnerMatches();
        return copyReady_ || Failed(why, "present_chain_desc", E_FAIL);
    }
    HRESULT Present(const Frame& frame) noexcept
    {
        const ULONGLONG began = GetTickCount64();
        CollectRetired();
        for (uint32_t i = 0; i < (std::min)(frame.drops, kDrops); ++i)
            for (Known& known : textures_)
                if (known.id == frame.drop[i] && known.id) {
                    Opened old;
                    old.resource = std::move(known.resource);
                    known = {};
                    Retire(old);
                }
        live::SceneCapture scene = Capture(frame);
        HRESULT result = S_OK;
        colour12_ = buffers_[frame.buffer % kBuffers];
        List* const entry = BeginCarry(result);
        if (entry && Carry(*entry, frame.number, result)) {
            scene_ = scene;
            result = PresentInner(frame.sync, !frame.sync && tearing_ ? frame.flags & DXGI_PRESENT_ALLOW_TEARING : 0u);
            ++presents_;
        } else queue_->Wait(sharedFence12_.Get(), frame.number);
        // After the feed's own lists, submitted inside the present: the game's side may write everything again.
        const HRESULT signalled = queue_->Signal(shown_.Get(), frame.number);
        if (const ULONGLONG took = GetTickCount64() - began; took >= 400 && slowSaid_++ < 8)
            Log(L"frame %llu took %llu ms: the game's side has drawn up to %llu, this one is done up to %llu, its queue up to %llu of %llu",
                frame.number, took, sharedFence12_->GetCompletedValue(), shown_->GetCompletedValue(), ownFence_->GetCompletedValue(), ownValue_);
        return FAILED(result) ? result : signalled;
    }
    HRESULT CheckSpace(uint32_t space, uint32_t& support) noexcept
    {
        return inner3_ ? inner3_->CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE(space), &support) : E_FAIL;
    }
    HRESULT SetSpace(uint32_t space) noexcept { return inner3_ ? inner3_->SetColorSpace1(DXGI_COLOR_SPACE_TYPE(space)) : E_FAIL; }
    HRESULT SetHdr(uint32_t type, void* data) noexcept
    {
        return inner4_ ? inner4_->SetHDRMetaData(DXGI_HDR_METADATA_TYPE(type), type == DXGI_HDR_METADATA_TYPE_HDR10 ? sizeof(DXGI_HDR_METADATA_HDR10) : 0,
            type == DXGI_HDR_METADATA_TYPE_HDR10 ? data : nullptr) : E_FAIL;
    }
    HRESULT Failure() const noexcept { return FAILED(failure_) ? failure_ : E_FAIL; }
    uint64_t Presents() const noexcept { return presents_; }

private:
    HRESULT Lost() noexcept override { return device12_->GetDeviceRemovedReason(); }
    // A handle the game's side gave: opened and closed.
    template<class T> bool Take(uint64_t handle, ComPtr<T>& out) noexcept
    {
        out.Reset();
        if (!handle) return false;
        const HRESULT hr = device12_->OpenSharedHandle(Handle(handle), IID_PPV_ARGS(&out));
        CloseHandle(Handle(handle));
        return SUCCEEDED(hr) && out;
    }
    bool Describe(const Chain& chain, const char*& why) noexcept
    {
        gameDesc_ = DXGI_SWAP_CHAIN_DESC1{};
        gameDesc_.Width = chain.width;
        gameDesc_.Height = chain.height;
        gameDesc_.Format = DXGI_FORMAT(chain.format);
        gameDesc_.SampleDesc.Count = 1;
        gameDesc_.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        gameDesc_.BufferCount = kBuffers;
        gameDesc_.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        // The size, the format and the colour space were settled on the game's side of the bridge.
        twin_ = presentFormat_ = gameDesc_.Format;
        hdr10Asked_ = hdr10_ = outputAtWindow_ = gameSpaceSet_ = false;
        for (uint32_t i = 0; i < kBuffers; ++i)
            if (!Take(chain.buffers[i], buffers_[i])) return Failed(why, "buffers", E_FAIL);
        colour12_ = buffers_[0];
        return true;
    }
    ID3D12Resource* Find(const Texture& texture) noexcept
    {
        if (!texture.id) return nullptr;
        for (Known& known : textures_)
            if (known.id == texture.id) return known.resource.Get();
        if (!texture.handle) return nullptr;
        for (Known& known : textures_) {
            if (known.id) continue;
            if (!Take(texture.handle, known.resource)) return nullptr;
            known.id = texture.id;
            return known.resource.Get();
        }
        CloseHandle(Handle(texture.handle));
        return nullptr;
    }
    live::SceneCapture Capture(const Frame& frame) noexcept
    {
        live::SceneCapture scene{};
        scene.depth = Find(frame.depth);
        if (scene.depth) {
            scene.depthRead = DXGI_FORMAT(frame.depth.format);
            scene.depthWidth = frame.depth.width;
            scene.depthHeight = frame.depth.height;
            scene.depthFresh = frame.depth.fresh != 0;
            scene.depthDraws = frame.depth.draws;
            scene.depthKey = frame.depth.key;
            scene.reversedKnown = frame.reversedKnown != 0;
            scene.reversed = frame.reversed != 0;
            scene.depthTargets = frame.depthTargets;
        }
        scene.velocity = Find(frame.velocity);
        if (scene.velocity) {
            scene.velocityFormat = DXGI_FORMAT(frame.velocity.format);
            scene.velocityWidth = frame.velocity.width;
            scene.velocityHeight = frame.velocity.height;
            scene.velocityFresh = frame.velocity.fresh != 0;
            scene.velocityDraws = frame.velocity.draws;
            scene.velocityKey = frame.velocity.key;
            scene.velocityCandidates = frame.velocityCandidates;
        }
        scene.gameInput = frame.gameInput;
        scene.gameScaleX = frame.scaleX;
        scene.gameScaleY = frame.scaleY;
        scene.jitterDeclared = frame.jitterDeclared != 0;
        scene.gameJitterX = frame.jitterX;
        scene.gameJitterY = frame.jitterY;
        scene.gameReset = frame.gameReset != 0;
        return scene;
    }

    struct Known { ComPtr<ID3D12Resource> resource; uint32_t id = 0; };
    std::array<Known, 64> textures_{};
    std::array<ComPtr<ID3D12Resource>, kBuffers> buffers_;
    ComPtr<ID3D12Fence> shown_;
    bool claimed_ = false;
    uint32_t slowSaid_ = 0;
    uint64_t presents_ = 0;
};

std::atomic<uint64_t> gPresents{0};
void DescribeRemote(char* text, size_t count) noexcept
{
    snprintf(text, count, "32-bit game presents=%llu", static_cast<unsigned long long>(gPresents.load(std::memory_order_relaxed)));
}

class Server
{
public:
    HRESULT Answer(Shared& shared) noexcept
    {
        const char* why = "";
        HRESULT result = E_UNEXPECTED;
        try {
            switch (shared.ask) {
            case Ask::eWarm:
                memcpy(&adapter_, shared.luid, sizeof(adapter_));
                result = Warm(why);
                break;
            case Ask::eOpen:
                if (!remote_ && FAILED(result = Warm(why))) break;
                live::RemoteCreating(seat_);
                result = remote_->Open(shared.chain, why) ? S_OK : remote_->Failure();
                live::RemoteCreating(Seat::eNone);
                if (FAILED(result)) remote_.reset();
                break;
            case Ask::eResize:
                result = remote_ ? remote_->Resize(shared.chain, why) ? S_OK : remote_->Failure() : E_UNEXPECTED;
                break;
            case Ask::ePresent:
                if (!remote_) break;
                result = remote_->Present(shared.frame);
                gPresents.store(remote_->Presents(), std::memory_order_relaxed);
                shared.shown = mfgunlock::scenefeed::Read().shown;
                break;
            case Ask::eCheckSpace: if (remote_) result = remote_->CheckSpace(shared.space, shared.support); break;
            case Ask::eSetSpace: if (remote_) result = remote_->SetSpace(shared.space); break;
            case Ask::eHdr: if (remote_) result = remote_->SetHdr(shared.hdrType, shared.hdr); break;
            case Ask::eClose: Close(); result = S_OK; break;
            default: break;
            }
        } catch (...) { why = "exception"; result = E_FAIL; }
        if (FAILED(result) && *why) Log(L"for the 32-bit game: request %u failed at %hs 0x%08X", unsigned(shared.ask), why, unsigned(result));
        strncpy_s(shared.why, why, _TRUNCATE);
        return result;
    }
    void Close() noexcept
    {
        remote_.reset();
        vulkan_front::RemoteActive(nullptr);
    }

private:
    HRESULT Warm(const char*& why)
    {
        // DLSS-G that does not start leaves XeMFG, where the player switched it on (RemoteSeat).
        for (int attempt = 0; attempt < 2; ++attempt) {
            seat_ = live::RemoteSeat(why);
            if (seat_ == Seat::eNone) return E_NOINTERFACE;
            if (const auto prepare = mfgunlock::scenefeed::callbacks().before_vulkan_chain) prepare();
            auto made = std::make_unique<Remote>();
            if (made->Warm(adapter_, seat_, why)) {
                remote_ = std::move(made);
                vulkan_front::RemoteActive(&DescribeRemote);
                why = "";
                Log(L"ready for the 32-bit game: seat=%hs", live_policy::SeatName(seat_));
                return S_OK;
            }
            const HRESULT failure = made->Failure();
            Log(L"for the 32-bit game: seat=%hs failed at %hs 0x%08X", live_policy::SeatName(seat_), why, unsigned(failure));
            if (seat_ != Seat::eDlssg) return failure;
        }
        return E_FAIL;
    }
    std::unique_ptr<Remote> remote_;
    LUID adapter_{};
    Seat seat_ = Seat::eNone;
};
}
}

int mfgunlock::scenefeed::Serve32(HANDLE map, HANDLE ask, HANDLE answer, HANDLE game) noexcept
{
    using namespace scene_feed::game32;
    auto* const shared = static_cast<Shared*>(MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
    if (!shared || shared->version != kVersion || shared->size != sizeof(Shared)) return 3;
    static Server server;
    const HANDLE waits[] = {ask, game};
    for (;;) {
        const DWORD got = MsgWaitForMultipleObjects(2, waits, FALSE, INFINITE, QS_ALLINPUT);
        for (MSG message; PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE);) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        if (got == WAIT_OBJECT_0 + 1 || got == WAIT_FAILED) break;
        if (got != WAIT_OBJECT_0) continue;
        if (shared->ask == Ask::eQuit) break;
        shared->result = server.Answer(*shared);
        SetEvent(answer);
    }
    scene_feed::bridge::Log(L"the 32-bit game has ended");
    server.Close();
    return 0;
}
