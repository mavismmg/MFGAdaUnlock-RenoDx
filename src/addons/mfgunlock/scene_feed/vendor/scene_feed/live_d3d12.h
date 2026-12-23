#pragma once
// SceneFeed live, DirectX 12 observer: finds the game's main depth target and its best velocity candidate while the
// game records its frame, and copies both for the feed at Present.
//
// It watches. With two exceptions it never changes what the game draws and records nothing on the game's own command
// lists. The second is the game's anti-aliasing pass, which DLSS takes the place of (SetGameEffects, SetTaaEvent
// below, d3d12taa.1). The first is the sub-pixel jitter (SetJitter below), which is off unless the feed gives it a non-zero
// offset: while it is on, a moved copy of the game's viewport goes onto the game's list for as long as the scene's
// depth target is bound, and the game's own goes back after it. An offset that is not within half a pixel, or one
// given while no chain is attached, leaves it off, and Detach turns it off; a list that holds a moved viewport at
// that moment is given the game's own back when it next binds targets or sets a viewport, attached or not.
//
// The copies are recorded on the feed's list at Present, around barriers that put each game resource back in the
// state it was found in. Hooks are placed once per process (MinHook on the vtable bodies, as census_d3d12.cpp does)
// and keep observing pipeline creation, cache loads and view definitions before the first chain. The draw and
// dispatch handlers check whether they are active. The census (census_d3d12) hooks the same entries, so the two never
// run together: the feed is off while the census is on (live::Wanted).
//
// Selection rules are live_policy.h's: scene-sized targets only (SceneSized), the depth target with the most draws
// (DepthPicker), reversed depth from the clear value (DepthDirection), velocity candidates by view format
// (VelocityRank) with the most draws among the best rank.
#include "live_types.h"
#include <dxgi.h>
#include "../game_inputs/game_inputs.h"

namespace scene_feed::live12
{
// From the D3D12CreateDevice gateway, as early as possible: render-target and depth views are created long before
// the first frame. Does nothing unless the feed is wanted (live::Wanted) and the census is off.
void OnDevice(IUnknown* device) noexcept;

// The chain the feed serves, its presenting queue, and the size of its back buffers. One chain at a time; a second
// Attach replaces the first. False: hooks could not be placed (the reason is logged once).
bool Attach(IDXGISwapChain* chain, ID3D12CommandQueue* queue, uint32_t width, uint32_t height) noexcept;
void Detach() noexcept;
// After the feed has ordered the new OptiScaler queue after the old one.
bool UseQueue(ID3D12CommandQueue* queue) noexcept;
void Resized(uint32_t width, uint32_t height) noexcept;
bool Attached() noexcept;

// At Present, on the presenting thread, before the frame is presented. Records into `list` (open, created on the
// game's device, executed by the caller on the presenting queue before Present) the copies that bring this frame's
// depth and velocity into textures of the observer's, and fills `out`. A member of `out` stays null when nothing
// usable was seen; the return value is whether anything was recorded or kept.
bool Capture(ID3D12GraphicsCommandList* list, live::SceneCapture& out) noexcept;

// After the present returned: the frame boundary for the statistics.
void EndFrame() noexcept;
void PresentedTexture(ID3D12Resource* target) noexcept;
void MotionAudit(uint64_t key, bool accepted) noexcept;
void DepthAudit(uint64_t key) noexcept;
uint64_t PassLayout() noexcept;

// Sub-pixel jitter for DLSS / DLAA (V1.8). This is the one thing the observer changes in what the game draws, and
// only while the feed asks for it: with a non-zero offset set, a viewport the game sets (or has set) while the
// scene's depth target is bound for drawing is moved by (x, y) pixels (TopLeftX + x, TopLeftY + y; |x|, |y| < 0.5).
// Only a viewport that covers the whole target is moved, and the game's own viewport is put back as soon as another
// depth target (or none) is bound. Shadow maps, cube faces, post-processing and the interface are never moved. The
// game's velocity values do not contain the offset (they come from its matrices), which is what DLSS expects.
// (0, 0) turns it off. Called on the presenting thread after a present; it applies to commands recorded from then
// on. The capture reports the offset the captured depth was really drawn with (jitterX, jitterY, jittered,
// jitterMixed).
void SetJitter(float x, float y) noexcept;

// mipbias.1: the texture mip bias, in hundredths of a mip level, while the feed's DLSS upscales (0: none). A sampler
// mip_bias::Classify says is a material's is made (CreateSampler, CreateSampler2) with it added to the game's own bias,
// and a copy of one the game made (CopyDescriptors, CopyDescriptorsSimple) is written again with it where the one it
// came from carries another. Descriptors already in place are never written: those keep their bias until the game
// writes them again. Static samplers in root signatures are left alone. Called by the feed every frame; held at 0
// without a chain or when the samplers' hooks could not be placed.
void SetMipBias(int32_t centi) noexcept;
// Whether the samplers' hooks are placed (the bias can be applied at all).
bool MipBiasHooked() noexcept;
// One line for the feed's log: the bias, the samplers made per verdict, copies written again.
void DescribeMipBias(char* text, size_t count) noexcept;

// One line for the feed's periodic log entry: targets seen, the picks, why something was left out.
void Describe(char* text, size_t count) noexcept;

// ---- The game's camera at the scene's depth draws (gamecam.1, live_policy::SceneCameraAt) ----
// While on, the draws into the scene's depth target are looked at for what they bind for the vertex stage (root
// constant buffers, constant buffers in descriptor tables, root constants); a constant buffer is read on the CPU where
// the game wrote it, in a buffer of an upload heap it mapped (Map and Unmap are hooked for that, from the device on).
// The place the camera is in is found once at Capture among the frame's most-drawn places; from then on it is read at
// each list's first such draw. The frame's camera with the frame before's gives the capture its ClipToPrevClip
// (SceneCapture::gameCamera, gameCameraStored); where the game's anti-aliasing constants tell no camera offset, the
// camera's own jitter is the one DLSS is given in the pass's place. Called by the feed every frame ([SceneFeed] CameraRead).
void SetCameraRead(bool on) noexcept;
// Whether the camera's own jitter may be given to DLSS at the anti-aliasing pass: not while the feed found the camera
// disagreeing with the game's own vectors (live_policy::CameraTrust). Called by the feed every frame.
void SetCameraTrusted(bool trusted) noexcept;
// One line for the log: the hooks, the upload buffers mapped, where the camera was found, reads, frames with a camera and
// with ClipToPrevClip, places searched, identified and lost, offsets given to the anti-aliasing pass, the last jitter and
// field of view.
void DescribeCamera(char* text, size_t count) noexcept;

// ---- The game's own temporal anti-aliasing (V1.8 d3d12taa.1) ----
// DLSS takes the place of the game's anti-aliasing and never runs on top of it.
// While the feed watches (SetGameEffects), every compute dispatch and every
// full-screen-shaped draw on a list of the game's is judged by how it is wired, as the DirectX 11 observer judges its
// passes (live_policy::JudgeComputeEffect, JudgeEffect): what it reads and writes comes from the root signature it
// runs with, the descriptor tables and root arguments on the list, and the registers its shader declares
// (d3d12_bindings.h), and "drawn this frame" from what the game's lists recorded writing since the last present. Only
// one pass a frame counts: where more than one pipeline's pass is judged so (a temporal reflection pass before the
// anti-aliasing one), the pipeline whose pass reads the picture drawn last, once that pick has held for two frames;
// until then the frame's first is found and kept. Its constants are read every frame (root constants as they are set;
// constant buffers copied on the feed's list at Capture and read back a few frames later) and the game's camera
// offset is found among them (live_policy::FindGameJitter); this frame's is the one a period earlier.
//   - Found, and the camera offset of this frame not known, or nothing asked of it: the pass runs as the game made it
//     and the capture says taaKept (the feed does not run DLSS on that frame).
//   - The TAA event (SetTaaEvent, a handler set): the pass, a compute dispatch on a direct list that reads the scene's
//     depth and vectors, goes to the handler before it is recorded, with what DLSS needs; the handler records the
//     frame's composition and DLSS on the game's list, DLSS's image into the pass's output, and the pass is not
//     recorded. Whatever the handler leaves bound (descriptor heaps, root signatures and arguments, pipeline state)
//     is put back as the game had it before anything else of the game's is recorded. TaaAnswer::eNotRun (DLSS warming
//     up): the pass is recorded as the game made it. eRefused: as if no event were asked.
//   - Left out (SetGameEffects(.., true)): the picture the pass reads is copied over each output of its that takes it
//     (live_policy::PlaceTaaOutputs), between barriers from and back to the states the game's own barriers on that
//     list left them in, and the pass is not recorded; one with outputs nothing goes over (a reduced copy) is
//     recorded first. DLSS then runs at the present with the game's camera offset (capture: taaLeftOut).
// A pass with outputs or inputs whose state is not known stays as the game made it, and the capture says why once.
struct TaaPass
{
    ID3D12GraphicsCommandList* list = nullptr;     // the game's, open: the pass would be recorded next
    // This frame's picture the pass reads, in a state that includes NON_PIXEL_SHADER_RESOURCE (the pass reads it in
    // compute), and the typed format a view of it reads.
    ID3D12Resource* picture = nullptr;
    DXGI_FORMAT pictureFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;
    uint32_t left = 0, top = 0;  // Same proven active rectangle in colour, depth and motion when offset.
    // Where the pass writes its image, in UNORDERED_ACCESS; `outputViewFormat` is the typed format the pass writes.
    ID3D12Resource* output = nullptr;
    DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN, outputViewFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t outputWidth = 0, outputHeight = 0;
    // The scene's depth and vectors, read by the pass too (so readable in compute as they are).
    ID3D12Resource* depth = nullptr;
    DXGI_FORMAT depthFormat = DXGI_FORMAT_UNKNOWN;   // the texture's
    uint32_t depthWidth = 0, depthHeight = 0, depthDraws = 0;
    bool reversedKnown = false, reversed = false;
    uint64_t depthKey = 0;
    ID3D12Resource* velocity = nullptr;
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;   // the game's render-target view format
    uint32_t velocityWidth = 0, velocityHeight = 0, velocityDraws = 0;
    uint64_t velocityKey = 0;
    // The game's camera offset this frame, in pixels of the scene as the game stores it, and its period.
    float jitterX = 0.0f, jitterY = 0.0f;
    uint32_t period = 0;
};
enum class TaaAnswer : int { eRefused = 0, eNotRun = 1, eDone = 2 };
using TaaHandler = TaaAnswer (*)(const TaaPass& pass) noexcept;
void SetTaaHandler(TaaHandler handler) noexcept;
// MFG Unlock: FSR 2 built into the engine as shaders of its own, with no DLL to hook. Its chain of passes is followed on
// the list, and its last one (the sharpening, which writes the picture at the screen's size) goes to the handler first as
// the call the DLL would have been given: on Answer::eReplaced the pass is not recorded, otherwise the game's runs.
void SetUpscalerHandler(game_inputs::CallHandler handler) noexcept;
// Called by the feed every frame. `watch`: judge the game's passes (DLSS asked for); `leaveOutTaa`: leave the
// anti-aliasing pass out when the camera offset is known (DLSS runs, or waits only on that).
void SetGameEffects(bool watch, bool leaveOutTaa) noexcept;
// Called by the feed every frame: whether the anti-aliasing pass goes to the handler (a DLSS mode is picked).
void SetTaaEvent(bool on) noexcept;

// A game whose D3D12CreateDevice none of the menu's gateways sees (one that links it in its import table: Elden Ring)
// gets the observer's hooks only at its first swap chain, after its root signatures and pipelines were made, which the
// anti-aliasing finder needs. Called once the game enumerates an adapter through the menu's factory, before it makes
// its device: the observer then hooks d3d12.dll's D3D12CreateDevice itself, so OnDevice runs for the device the game
// makes (which places the hooks only where the feed is wanted, as from a gateway). An earlier enumeration without
// d3d12.dll can be followed by another once the game has loaded it. Does nothing once the hooks are placed.
void WatchDeviceCreation() noexcept;

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
// Model a first enumeration without the runtime even though the WARP executable itself links d3d12.lib.
void WatchBeforeRuntime() noexcept;
bool HooksPlaced() noexcept;
// The separate TAA fixture can also place the hooks directly.
bool Force(ID3D12Device* device) noexcept;
bool Reflected(ID3D12PipelineState* pipeline, bool compute) noexcept;
void ObserveStream(ID3D12PipelineState* pipeline, const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept;
// How many passes the last frame's trace back from the screen took for the anti-aliasing, and for other effects with a history.
struct TracedPasses { uint32_t temporal = 0, others = 0; };
TracedPasses Traced() noexcept;
void Reset() noexcept;
}
#endif
}
