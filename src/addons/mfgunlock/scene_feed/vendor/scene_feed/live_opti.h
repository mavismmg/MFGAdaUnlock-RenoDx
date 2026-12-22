#pragma once
// SceneFeed live, OptiScaler FG input (V1.8 optiinput.1): the feed's depth, motion vectors and camera go to
// OptiScaler's frame generation outputs (XeFG, FSR FG, its own DLSSG) through the plugin API's FG input provider
// kind (optiscaler_plugin.h "FG input", OptiProvider_FgInput).
//
// OptiScaler owns everything that presents: the swap chain (its wrapper, and for a DirectX 11 game its own DirectX 11
// with DirectX 12 swap chain), the frame generator, its Streamline, latency and the multiplier. The feed observes the
// game, composes on OptiScaler's queue and hands each present's textures over; the DLSS-G seat and the bridge never run
// on this route (DLSS does, through OptiScaler, optiupscale.1 below). The feed runs here only when OptiScaler's ini
// selects the input (live.h Wanted).
//
// A present, on the thread that presents (OptiScaler's calls):
//   FrameEnd   DirectX 11 only, at the start of the game's present: the observer finishes its copies on the immediate
//              context and the feed's shared fence is signalled after them
//   Frame      in OptiScaler's FG present, before the generator dispatches: the queue waits for that fence, the feed
//              records and submits its frame on the queue and fills OptiScaler's frame (live::opti::Frame)
//   Presented  after the present
// A Unity game on DirectX 11 also gets the scene event (live_bridge.h SceneEvent) on its render thread: there the
// camera's image and the frame's depth and vectors cross over and the frame is composed before its present, because
// Unity has left its depth flat by then (V1.8 alpha.16).
//
// optiupscale.1: the feed's DLSS runs on this route too, as OptiScaler's upscaler input (optiscaler_plugin.h
// "Upscaling"): the attach brings OptiScaler's upscale entry points, and whatever OptiScaler is set to upscale with
// for DirectX 12 (DLSS, DLAA, FSR, XeSS) runs on the feed's picture, depth, vectors and jitter where the DLSS-G seat's
// Streamline would. The feed picks the render size (the menu's DLSS mode); OptiScaler what upscales it. At a Unity
// game's scene event the upscaled scene goes over the back buffer, or the game draws its interface over it at the
// window's size, as behind the bridge.
#include "live_policy.h"
#include "live_types.h"
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

struct OptiFgAttach;
struct OptiFgPresent;
struct OptiFgFrame;
struct OptiUpscale;

namespace scene_feed::live11
{
struct TaaPass;   // live_d3d11.h
struct ColourPass;
}

namespace scene_feed::live_opti
{
// The name OptiScaler lists the input under; [FrameGen] CustomFGInput names it (the FG Nvngx provider's name too).
inline constexpr char kName[] = "MFGUnlocker";
inline constexpr wchar_t kNameW[] = L"MFGUnlocker";

// The entry points OptiScaler asks for by name (an OptiGetProcFn); null for any other name.
void* GetProc(void* userData, const char* exportName) noexcept;
// OptiPluginInit registered the input (RegisterProvider returned true): this OptiScaler has the FG input kind.
void NoteRegistered() noexcept;
bool Registered() noexcept;

// optigaps.1: what this OptiScaler offers beyond the base contract (OptiFgAttach::features, OptiFgFeature_*; 0 in an
// OptiScaler before them), kept from the attach until ForgetUpscaler.
uint32_t Features() noexcept;

// OptiScaler may replace its FG queue without another attach. Check the actual back buffer and order a
// replacement direct queue after all the old queue's work before the caller switches both observers and feed.
// nullptr means the frame is usable (changed says which queue). Otherwise no queue may read the frame.
bool SameObject(IUnknown* a, IUnknown* b) noexcept;
// Identity only. Commands and resources still go through the interfaces the host supplied.
class QueueDevice
{
    Microsoft::WRL::ComPtr<IUnknown> reported_;
    Microsoft::WRL::ComPtr<ID3D12Device> base_;
public:
    QueueDevice() = default;
    explicit QueueDevice(IUnknown* device) noexcept : reported_(device) {}
    bool Matches(IUnknown* other, bool& viaBase) noexcept;
};
struct PresentCheck
{
    HRESULT ownerResult = S_OK;
    bool viaBase = false;
    bool changed = false;
};
bool DirectNode(const D3D12_COMMAND_QUEUE_DESC& queue, UINT nodes) noexcept;
const char* CheckPresent(const OptiFgPresent& present, QueueDevice& device, ID3D12CommandQueue* current,
    ID3D12Fence* fence, uint64_t& value, PresentCheck& check) noexcept;
bool UseQueue11(ID3D12CommandQueue* queue) noexcept;
bool HoldFrame(OptiFgFrame& frame) noexcept;

// ---- The DirectX 11 side, called by the feed with its lock held.
// The game's device, its immediate context and the chain the game holds (OptiScaler's, buffer 0 is the game's back
// buffer), OptiScaler's DirectX 12 device and the queue its generator reads on, and the back buffer's size. The
// observer attaches and the shared fence is made. False: no DirectX 11 feed (the reason is logged).
bool Attach11(ID3D11Device* device, ID3D11DeviceContext* context, IDXGISwapChain* gameChain, ID3D12Device* device12,
    ID3D12CommandQueue* queue, uint32_t width, uint32_t height, bool requireObserver = false) noexcept;
// A timed-out feed retains its GPU references and won't attach again in this process.
void Detach11(bool drained = true) noexcept;
void Resized11(uint32_t width, uint32_t height) noexcept;
// OptiFgInput_FrameEnd. optigaps.1: `fgWidth` x `fgHeight` is the FG swap chain's back buffer (the last present's);
// while it is larger than the game's back buffer (OptiScaler keeps it at the window's size, OptiFgOption_OutputAtWindow),
// the game's frame is also copied, at its own size, into a texture both devices see, for Color11.
void FrameEnd11(uint32_t fgWidth, uint32_t fgHeight) noexcept;
// Plain D3D11 chain. Capture and round-trip the current frame over the same
// shared fence as the scene event. Never write back a failed or early frame.
bool BeginPresent11(live::SceneColor& image) noexcept;
bool FinishPresent11(bool copyBack) noexcept;
// Inside the feed's recording: this frame's capture as resources of OptiScaler's device. At a present the queue first
// waits for FrameEnd11's fence; a present without a FrameEnd11 since the last one has no capture (false). Inside the
// scene event it answers with what the event brought across.
bool Capture11(live::SceneCapture& out) noexcept;
// optigaps.1: in a present's Frame, before its recording: the game's frame at its own size, when the FG swap chain is
// larger (as bridge::Color answers behind the bridge); OptiScaler's queue waits for FrameEnd11's copy first. False when
// the two are the same size, or the frame is FP16 (OptiScaler encodes it as HDR10 on its way across, and DLSS's image
// would not be).
bool Color11(live::SceneColor& out) noexcept;
// After the present returned.
void EndFrame11() noexcept;
// One line for the feed's periodic log entry.
void Describe11(char* text, size_t count) noexcept;

// The scene event (Unity's camera finished the scene, on its render thread): the camera's image and the frame's depth
// and vectors cross over, the queue waits for them, and `handler` composes (live.cpp's, with the feed's lock held).
// The camera's image is the game's own when it finished in the back buffer, else a render texture (stored upside down).
// optiupscale.1: with OptiScaler's upscaler `target` is a texture at the back buffer's size the handler may upscale
// into (true: it did, and its list is submitted on the queue); the game's context then waits for the queue and copies
// it over the back buffer (the camera finished there), or reads it in the camera's place and draws its interface at
// the back buffer's size (live_d3d11.h OpenRedirect). Without the upscaler `target` is null.
using SceneHandler = bool (*)(const live::SceneColor& scene, ID3D12Resource* target) noexcept;
void SceneEvent11(SceneHandler handler) noexcept;
// "in_place" / "upscaled": the last event's upscaled scene went on screen (as bridge::SceneWhy says it).
const char* SceneWhy() noexcept;
// optigaps.1: Unreal's anti-aliasing pass on DirectX 11 (live_d3d11.h TaaPass, the bridge's TAA event of alpha.29), on
// the game's render thread: the part of the pass's picture the scene fills crosses over, `handler` upscales it into a
// texture at the pass's output size (OptiScaler's upscaler), and the game's context waits for that and copies it over
// the pass's output, so the rest of the frame works on DLSS's image. True: it is in the output. "taa" in SceneWhy then.
bool TaaEvent11(const live11::TaaPass& pass, SceneHandler handler) noexcept;
bool ScaleEvent11(const live11::ColourPass& pass, SceneHandler handler, ID3D11ShaderResourceView** view) noexcept;

// ---- optiupscale.1: OptiScaler's upscaler, called by the feed with its lock held.
// The attach's upscale entry points, kept until Forget (an OptiScaler without them, or an attach struct too small for
// them, leaves DLSS off on this route).
void NoteUpscaler(const OptiFgAttach& attach) noexcept;
void NoteNgx() noexcept;
void NoteNgxResult(const char* why) noexcept;
void ForgetUpscaler() noexcept;
// Whether this attachment can upscale; `why` names what is missing when not.
bool UpscalerOffered(const char*& why) noexcept;
// optiupscale.3: output / render size per axis that OptiScaler's menu asks for (its upscale ratio override, else its
// ratio for `pick`'s quality, Native for eGame: 1 unless the player set one). Without OptiScaler's ratio call (an older
// OptiScaler, or none attached): `pick`'s own ratio, 1 for eGame. Reads OptiScaler's settings, takes no lock.
double UpscalerRatio(live_policy::DlssMode pick) noexcept;

// One evaluation, as seat_dlssg::Upscale describes it: the picture (left in `colorState`) and how much of it is the
// render size, and the output (UNORDERED_ACCESS, left in it) at the output size.
struct Upscale
{
    ID3D12Resource* color = nullptr;
    uint32_t colorState = 0;
    uint32_t renderWidth = 0, renderHeight = 0;
    ID3D12Resource* output = nullptr;
    uint32_t outputWidth = 0, outputHeight = 0;
    live_policy::DlssQuality quality = live_policy::DlssQuality::eNone;
    bool hdr = false;                  // the picture holds scene-referred values
    float cameraVerticalFov = 0.0f;    // radians, 0 for the stand-in (camera_matrix::kVerticalFov)
    float frameTimeMs = 0.0f;
};
enum class Upscaled : uint32_t { eEvaluated = 0, eSkipped = 1, eFailed = 2 };
// OptiScaler's upscaler recorded on `list` (an open list of OptiScaler's DirectX 12 device) for `frame`: its depth and
// vectors (NON_PIXEL_SHADER_RESOURCE, at the render size), jitter, reset and depth direction. eEvaluated: the output
// holds the frame once the list ran. eSkipped: not this frame (OptiScaler is making or changing its upscaler), the output
// is untouched. eFailed: these inputs cannot be upscaled.
Upscaled RunUpscaler(ID3D12GraphicsCommandList* list, const live::FeedFrame& frame, const Upscale& upscale) noexcept;
// Once every list an evaluation was recorded on has finished on the GPU.
void ReleaseUpscaler() noexcept;
// What OptiScaler said it upscales with ("XeSS 2.1.0", "" before the first call), the last reason it did not, and
// how its calls went since Attach.
const char* UpscalerName() noexcept;
const char* UpscalerWhy() noexcept;
struct UpscaleCounts { uint64_t evaluated = 0, skipped = 0, failed = 0; };
UpscaleCounts UpscalerCounts() noexcept;

// The call OptiScaler gets (pure, for the tests): false and `why` when the frame cannot be upscaled as it is (no depth or
// vectors, sizes that differ, no quality).
bool FillUpscale(const live::FeedFrame& frame, const Upscale& upscale, ID3D12GraphicsCommandList* list, OptiUpscale& out,
    const char*& why) noexcept;
}
