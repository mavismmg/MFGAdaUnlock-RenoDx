#pragma once
// SceneFeed live: the DirectX 12 half of a bridge (V1.8.1, taken out of live_bridge.cpp as it was).
//
// A bridge gives a game that does not present with DirectX 12 a DirectX 12 presentation chain. Whatever the game draws
// with, this half is the same: a DirectX 12 device and queue on the game's adapter, the seat's chain on the game's window
// (through the menu's DXGI layer, live_host.h), the game's image carried into it per frame (copied, stretched to the
// window's size, or converted to HDR10), and what the feed asks for from inside that chain's present.
//
// The other half is the front, which derives from Back: it owns what the game holds (a DirectX 11 swap chain object in
// live_bridge.cpp, a VkSwapchainKHR in vulkan_front.cpp), gets the game's image into `colour12_` and raises the shared
// fence, and calls the steps here in the order they are declared. The front serializes every call.
//
// Shared textures rest in COMMON on this side. A copy source (or a texture a shader only reads) is promoted from COMMON
// and decays back when its list ends, so no barrier is recorded for one and the front may write it again once the queue
// has passed.
#include "scene_feed/live_policy.h"
#include "scene_feed/live_types.h"
#include "scene_feed/shared_texture.h"
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <vector>

namespace scene_feed::bridge
{
// Lists in flight on the bridge queue, which is also how many frames the game may run ahead of the GPU: DirectX 11's
// own default maximum frame latency, which nothing enforces while the hidden chain is not presented.
constexpr uint32_t kLists = 3;
constexpr UINT kPresentBuffers = 3;

// The bridge's log lines, and failures of a running bridge: each is logged the first time it happens in the process,
// never per frame.
void Log(const wchar_t* format, ...) noexcept;
enum Reason : uint32_t
{
    eBackBuffer = 1u << 0,
    eSignal = 1u << 1,
    eQueueWait = 1u << 2,
    eListBusy = 1u << 3,
    eRecord = 1u << 4,
    ePresentBuffer = 1u << 5,
    eRemoved = 1u << 6,
    eOpenDepth = 1u << 7,
    eOpenVelocity = 1u << 8,
    eResizeFormat = 1u << 9,
    eResizeColour = 1u << 10,
    eResizeInner = 1u << 11,
    eMismatch = 1u << 12,
    eStretch = 1u << 13,
    eSceneTextures = 1u << 14,
    eSceneSync = 1u << 15,
    eHdr10 = 1u << 16,
    eVulkanAcquire = 1u << 17,
    eVulkanPresent = 1u << 18,
    eStretchOver = 1u << 19,
};
bool First(uint32_t reason) noexcept;

// One bridge per process: claimed for the whole of a front's creation and until its last reference has gone.
bool Claim() noexcept;
void Unclaim() noexcept;

// The formats a bridge carries, and the one the shared colour texture and the presentation chain use for each. An sRGB
// back buffer's bytes are already encoded for the display, so they are carried as they are.
bool SupportedFormat(DXGI_FORMAT format) noexcept;
DXGI_FORMAT UnormTwin(DXGI_FORMAT format) noexcept;
// What a zero width or height means to a swap chain: the window's client area (8 when that is empty, as for a
// minimised window).
void ClientSize(HWND window, UINT& width, UINT& height) noexcept;

class Back
{
public:
    Back(const Back&) = delete;
    Back& operator=(const Back&) = delete;
    const live::SceneCapture& Scene() const noexcept { return scene_; }
    // The shared colour as the bridge's DirectX 12 device sees it, while the presentation chain is larger than it.
    bool Colour(live::SceneColor& out) const noexcept;

protected:
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    // One recording of the bridge queue; its allocator is reset once the queue's own fence passed `done`.
    struct List
    {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        uint64_t done = 0;
    };
    // An observer texture as the bridge's device sees it. A handle without a resource could not be opened and is
    // not tried again until the observer makes the texture anew.
    struct Opened
    {
        ComPtr<ID3D12Resource> resource;
        HANDLE handle = nullptr;
        uint64_t generation = 0;
    };
    // Released once the queue's own fence passed `after`.
    struct Retired
    {
        ComPtr<ID3D12Resource> resource;
        uint64_t after = 0;
    };

    Back() noexcept {}
    ~Back() = default;   // the front's destructor calls ReleaseBack

    // What a present answers when the frame could not be carried across: a removed device's reason (the game then
    // makes its devices and its chain again), otherwise success for a frame that is not shown. The front asks the
    // device the game draws with first, then device12_.
    virtual HRESULT Lost() noexcept = 0;

    // ---- creation, in this order. False: `why` names the step and failure_ is its result; ReleaseBack undoes what was
    // reached. Before MakeDevice the front has set window_, factory_, adapter_, seat_, gameDesc_, twin_, outputAtWindow_
    // and hdr10Asked_, and called DecideFormat.
    bool Failed(const char*& why, const char* step, HRESULT hr) noexcept;
    // The device on the game's adapter, and the queue the presentation chain presents from.
    bool MakeDevice(const LUID& adapter, const char*& why);
    // The fence both sides see. `handle` is the front's to open on the game's device and close.
    bool MakeSharedFence(HANDLE& handle, const char*& why);
    // The queue's own fence and its lists.
    bool MakeLists(const char*& why);
    // The presentation chain on the game's window. The seat takes it and the feed attaches from inside this call, so
    // what the feed asks the bridge for is there first: colour12_ must be made before.
    bool MakePresentChain(const char*& why);

    // ---- a frame
    // The queue's next recording, open, for this frame. Null: nothing to present, `result` is the present's answer.
    // From here every path closes the list: Carry, or Abandon where the front fails before it.
    List* BeginCarry(HRESULT& result) noexcept;
    bool Abandon(List& entry, uint32_t reason, const wchar_t* step, HRESULT hr, HRESULT& result) noexcept;
    // The image, complete in colour12_ once the shared fence reaches `value`, into the presentation chain's current
    // buffer. False as BeginCarry's null.
    bool Carry(List& entry, uint64_t value, HRESULT& result) noexcept;
    // The presentation chain's Present: the feed asks for the capture (scene_) from inside it.
    HRESULT PresentInner(UINT sync, UINT flags) noexcept;
    // The feed's handler of a scene event, which asks for the capture as it does inside a present.
    bool RunSceneHandler(bool (*handler)(const live::SceneColor&, ID3D12Resource*) noexcept, const live::SceneColor& scene,
        ID3D12Resource* target) noexcept;
    // The bridge whose presentation chain is presenting, or whose scene event is calling the feed, on this thread.
    static Back* Presenting() noexcept;
    static Back* InScene() noexcept;

    // ---- the queue's own fence, its lists, and what they still read
    uint64_t Mark() noexcept;
    bool WaitOwn(uint64_t value, DWORD milliseconds) noexcept;
    bool Drain() noexcept;
    void CollectRetired() noexcept;
    void Retire(Opened& slot) noexcept;
    List* NextList() noexcept;
    ID3D12Resource* Open(Opened& slot, const SharedTexture& shared, uint32_t reason, const wchar_t* name) noexcept;

    // ---- the presentation chain's size, format and colour space
    bool InnerMatches() noexcept;
    void WantedOutput(UINT& width, UINT& height) const noexcept;
    void DecideOutput() noexcept;
    void OutputText(wchar_t* text, size_t count) const noexcept;
    void DecideFormat() noexcept;
    bool SetInnerHdr10() noexcept;
    void PutGameSpace() noexcept;
    void SettleColour() noexcept;

    // ---- the stretch
    void ReleaseStretch() noexcept;
    bool CreateStretch(const char*& why, HRESULT& hr) noexcept;
    void PrepareStretch() noexcept;
    void Stretch(ID3D12GraphicsCommandList* list, uint32_t slot, ID3D12Resource* target) noexcept;

    // ---- the end
    // Everything of this side undone, in the order that leaves nothing in use by what is released after it. The front
    // has let go of the observer first, and has signalled the shared fence itself where the game's device was lost.
    void ReleaseBack() noexcept;
    // The bridge is no longer active for the feed: last of all, once the front's side has gone too.
    void Withdraw() noexcept;

    HRESULT failure_ = S_OK;

    // What the game has.
    HWND window_ = nullptr;
    live_policy::Seat seat_ = live_policy::Seat::eNone;
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<IDXGIAdapter> adapter_;
    DXGI_SWAP_CHAIN_DESC1 gameDesc_{};                    // as the game sees its chain

    // The DirectX 12 side.
    // MFG Unlock: the native ones, and as created (ReShade's wrappers).
    ComPtr<ID3D12Device> device12_, wrappedDevice_;
    ComPtr<ID3D12CommandQueue> queue_, wrappedQueue_;
    bool published_ = false;
    ComPtr<ID3D12Fence> sharedFence12_;
    uint64_t sharedValue_ = 0;                            // signalled on the game's side; starts at 1, only rises
    ComPtr<ID3D12Fence> ownFence_;
    uint64_t ownValue_ = 0;
    bool signalPending_ = false;
    HANDLE ownEvent_ = nullptr;
    std::array<List, kLists> lists_{};
    uint32_t nextList_ = 0;

    // The image's way across.
    DXGI_FORMAT twin_ = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> colour12_;
    bool copyReady_ = false;

    // The presentation chain: the menu's proxy over the seat's chain, on the game's window.
    ComPtr<IDXGISwapChain1> inner_;
    ComPtr<IDXGISwapChain3> inner3_;
    ComPtr<IDXGISwapChain4> inner4_;
    DXGI_FORMAT innerFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT innerFlags_ = 0;
    bool tearing_ = false;
    // Its size: the game's, or the window's client area (Request::outputAtWindow).
    bool outputAtWindow_ = false;                         // asked for, and not given up for want of the stretch
    UINT outputWidth_ = 0, outputHeight_ = 0;
    bool scaled_ = false;                                 // larger than the game's back buffer: the copy is a stretch
    ULONGLONG windowChecked_ = 0;                         // GetTickCount64 when a present last looked at the window

    // Request::hdr10: asked for; in use (the game's buffer is FP16 and the conversion stands); the presentation chain's
    // format (presentFormat_: R10G10B10A2 while converting, else the shared texture's); and the colour space the game
    // last set on its chain (kept on the hidden chain while converting, put on the presentation chain otherwise).
    bool hdr10Asked_ = false, hdr10_ = false;
    DXGI_FORMAT presentFormat_ = DXGI_FORMAT_UNKNOWN;
    DXGI_COLOR_SPACE_TYPE gameSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool gameSpaceSet_ = false;

    // The stretch, made when the window's size was asked for or to convert (Request::hdr10).
    ComPtr<ID3D12RootSignature> stretchRoot_;
    ComPtr<ID3D12PipelineState> stretchPipeline_;
    DXGI_FORMAT stretchFormat_ = DXGI_FORMAT_UNKNOWN;     // what stretchPipeline_ renders to
    bool stretchEncode_ = false;                          // stretchPipeline_ converts (EncodePS)
    ComPtr<ID3D12DescriptorHeap> stretchViews_, stretchTargets_;
    UINT viewStep_ = 0, targetStep_ = 0;

    // The capture as resources of this side's device, and the textures behind it.
    live::SceneCapture scene_{};
    Opened depth_, velocity_, otherDepth_, otherVelocity_, beforeUi_;
    // The scene event's textures: the camera's image at its own size (DLSS's input), and DLSS's image at the back
    // buffer's size.
    ComPtr<ID3D12Resource> scene12_, upscaled12_;
    std::vector<Retired> retired_;
};
}
