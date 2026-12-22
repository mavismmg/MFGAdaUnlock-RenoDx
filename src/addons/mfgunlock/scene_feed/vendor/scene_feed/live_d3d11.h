#pragma once
// SceneFeed live, DirectX 11 observer: finds the game's main depth target and its best velocity candidate while the
// game draws its frame, and copies both into textures the bridge's DirectX 12 device can open.
//
// It watches. What the game draws is changed in two cases: OpenRedirect (below), only after the bridge's scene event
// in a frame, and SetJitter (below): while the feed has set a non-zero
// offset there, the viewports that cover the scene's depth target are moved by it for as long as that target is
// bound, and RSGetViewports still answers with the game's own. No offset is set until the feed sets one, and with
// none set nothing the game draws or reads back is changed. Its other work on the game's immediate context is
// CopyResource (which touches no pipeline state) and, at Present, one command list recorded on a deferred context of
// its own and run with ExecuteCommandList(list, TRUE), so the game's pipeline state is as it left it. Map and Unmap
// are hooked to read what the game writes into its anti-aliasing pass's constant buffers (SetViewRead). Hooks are
// placed once per process (MinHook on the context's vtable bodies, as census_d3d11.cpp does), and on every other body
// the runtime later puts into a hooked entry (live_d3d11.cpp's head says when it does). They cost one atomic load
// per call while nothing is attached (the two viewport hooks: while no offset is set). The census (census_d3d11)
// hooks the same entries, so the two never run together.
//
// The game's deferred contexts (d3d11list.1) are followed too: their own function bodies carry the same hooks, what
// each records (binds, draws, depth clears, discards) is noted per command list, the notes travel with the list as its
// private data, and the immediate context's ExecuteCommandList replays them through the same rules just before the
// list runs. Nothing a deferred context records is changed, and every copy is still made on the immediate context.
//
// Selection rules are live_policy.h's: scene-sized targets only (SceneSized), the depth target with the most draws
// (DepthPicker), a copy before the clear or discard that ends the frame's busiest segment (SegmentCapture: Unity
// leaves the main depth flat by Present), reversed depth from the clear value (DepthDirection), velocity candidates
// by view format (VelocityRank) with the most draws among the best rank, copied when their write segment ends.
#include <Windows.h>
#include <d3d11.h>
#include <dxgiformat.h>
#include "scene_feed/shared_texture.h"
#include <cstdint>

namespace scene_feed::live11
{
// A texture of the observer's on the game's DirectX 11 device, shared by NT handle (D3D11_RESOURCE_MISC_SHARED |
// D3D11_RESOURCE_MISC_SHARED_NTHANDLE, no keyed mutex). The handle stays the observer's; `generation` changes
// whenever the texture behind it was created again (the bridge then opens it again).
using scene_feed::SharedTexture;

struct Capture
{
    SharedTexture otherDepth, otherVelocity, beforeUi;
    bool scaleLost = false;   // A previously verified native intermediate missed this present.
    uint64_t otherDepthKey = 0, otherVelocityKey = 0;
    bool otherReversed = false;
    SharedTexture depth;                 // R32_FLOAT: the game's depth values, converted by the observer
    bool depthFresh = false;
    bool reversedKnown = false, reversed = false;
    uint64_t depthKey = 0;
    uint32_t depthDraws = 0;

    SharedTexture velocity;              // the game's texels in a format a shared texture can carry
    DXGI_FORMAT velocityFormat = DXGI_FORMAT_UNKNOWN;   // the game's render-target view format
    bool velocityFresh = false;
    uint64_t velocityKey = 0;
    uint32_t velocityDraws = 0;

    uint32_t depthTargets = 0;
    uint32_t velocityCandidates = 0;

    // The offset the draws that wrote the captured depth were rasterised with (SetJitter), in pixels of the depth
    // target. `jittered` false: none was moved. `jitterMixed`: more than one offset was used within the frame.
    float jitterX = 0.0f, jitterY = 0.0f;
    bool jittered = false;
    bool jitterMixed = false;

    // The game's own temporal anti-aliasing (SetGameEffects, V1.8 alpha.10): this frame's pass was left out, and the
    // camera offset the game drew this frame with, in pixels of the scene, as the game stores it (its sign is the
    // feed's to settle); read from the pass's constants (live_policy::FindGameJitter), 0 when none is known. The pass
    // is left out only when that offset is known. `gameJitterPeriod`: frames after which it repeats (0: not found).
    bool taaLeftOut = false;
    float gameJitterX = 0.0f, gameJitterY = 0.0f;
    uint32_t gameJitterPeriod = 0;
    // The game's anti-aliasing pass was found this frame and ran as the game made it (alpha.32): its camera offset is
    // not known yet, or DLSS did not take its place. The feed does not run DLSS on such a frame.
    bool taaKept = false;

    // The part of its targets the scene was drawn in (alpha.29, live_policy::RegionOf): Unreal Engine 4 below 100 %
    // screen percentage draws it into the top-left of full-size targets. The depth above is cut to it (its size is
    // the part's); so is the velocity when it was copied in a frame that knew the part. False: the whole targets.
    bool regionPart = false;
    uint32_t regionWidth = 0, regionHeight = 0;

    // The game's own ClipToPrevClip for this frame (ue4view.1): read from Unreal Engine's view buffer at its
    // anti-aliasing pass (SetViewRead), in live::FeedFrame::camera's form. False: none read this frame.
    // unityview.1: or made from Unity's camera at the scene's depth draws, this frame's and the frame before's
    // (SetCameraRead); then `cameraStored`: its y runs as the depth is stored (Direct3D's clip space of the depth
    // target), and the feed turns it over where the composer reads that depth with its rows mirrored.
    bool cameraKnown = false;
    float camera[11]{};
    bool cameraStored = false;

    // V1.8 game inputs: this frame's depth and vectors are what the game handed XeSS (OfferGameInput). Its runtime
    // (game_inputs::Runtime), the vector scale it declared (stored value x scale = pixels at the velocity's size), its
    // jitter (gameJitterX/Y, as the call gives it) and whether it reset its history. 0: the observer's own picks.
    uint32_t gameInput = 0;
    float gameScaleX = 1.0f, gameScaleY = 1.0f;
    bool jitterDeclared = false, gameReset = false;
};

// ---- V1.8 game inputs: XeSS on DirectX 11 (game_inputs.h Call11)
// What the game handed XeSS, on the game's immediate context at the call (its textures valid for the call).
struct GameInput
{
    ID3D11Resource* depth = nullptr;
    ID3D11Resource* motion = nullptr;
    uint32_t depthWidth = 0, depthHeight = 0;    // the part XeSS reads; the texture must be that size
    uint32_t motionWidth = 0, motionHeight = 0;
    uint32_t runtime = 0;                        // game_inputs::Runtime
    float scaleX = 1.0f, scaleY = 1.0f, jitterX = 0.0f, jitterY = 0.0f;
    bool reset = false, invertedKnown = false, inverted = false;
    bool colourDepth = false;                    // a depth in a colour format is taken too (dlss11input.1: the game's DLSS)
};
// Copies the call's depth (through the observer's conversion) and vectors now, as this frame's capture in place of the
// observer's picks; the observer's own copies are left out for the rest of the frame, and CaptureFrame reports these
// with what the call declared. False: not attached, a texture that is not the call's size, or one it cannot copy (`why`).
bool OfferGameInput(const GameInput& in, const char** why = nullptr) noexcept;

// The game's device and immediate context, and the size of the back buffer the game renders to. One at a time.
// False: hooks could not be placed or the device cannot share textures (the reason is logged once).
bool Attach(ID3D11Device* device, ID3D11DeviceContext* immediate, uint32_t width, uint32_t height) noexcept;
void Detach() noexcept;
void Resized(uint32_t width, uint32_t height) noexcept;
bool Attached() noexcept;

// At the bridge chain's Present, on the game's presenting thread, before the bridge signals its fence: finishes
// this frame's copies on the immediate context and reports them. Everything it queued is covered by a fence the
// bridge signals on the same context afterwards.
bool CaptureFrame(Capture& out) noexcept;

// After the present returned: the frame boundary for the statistics.
void EndFrame() noexcept;

// Sub-pixel jitter for DLSS / DLAA (V1.8). This is the one thing the observer changes in what the game draws, and
// only while the feed asks for it: with a non-zero offset set, a viewport the game sets (or has set) while the
// scene's depth target is bound for drawing is moved by (x, y) pixels (TopLeftX + x, TopLeftY + y; |x|, |y| < 0.5).
// Only a viewport that covers the whole target is moved, and the game's own viewport is put back as soon as another
// depth target (or none) is bound. A draw shaped like a full-screen pass (a triangle or a quad, one instance) goes
// through the game's own viewport even then: it reads an image of the scene, and moved it would move the picture
// again (Subnautica runs four such passes with its depth bound); it is not counted among the depth's draws, though its
// colour target is still the frame's latest for LastColourTarget. Shadow maps, cube faces, post-processing and the
// interface are never moved. The game's velocity values do not contain the offset (they come from its matrices), which is what DLSS expects.
// (0, 0) turns it off. Called on the presenting thread after a present; it applies to commands recorded from then
// on. The capture reports the offset the captured depth was really drawn with (jitterX, jitterY, jittered,
// jitterMixed).
// An offset that is not a number, or half a pixel or more on either axis, is taken as (0, 0). The offset is read when
// a viewport is moved: where the game sets viewports or changes its targets, and at EndFrame for what stays bound
// into the next frame. So a call before EndFrame reaches that frame's first draw; one after it, the first viewport
// or target call of the frame. Nothing is moved before the scene's depth target has been picked, on a device whose
// depth cannot be handed over (below feature level 11_0 among them), or in what a deferred context records.
void SetJitter(float x, float y) noexcept;

// mipbias.1: the texture mip bias, in hundredths of a mip level, while the feed's DLSS upscales (0: none). From the
// next PSSetSamplers on, on the immediate context and deferred contexts alike, each sampler the game binds to the pixel
// shader that mip_bias::Classify says is a material's goes on as a twin of ours with the bias added to the game's own;
// the rest go on as they are. A sampler made at load is reached at its next bind, and a new value at each sampler's
// next bind. Called by the feed every frame; held at 0 while detached or when the hook could not be placed.
void SetMipBias(int32_t centi) noexcept;
// Whether the PSSetSamplers hook is placed (the bias can be applied at all).
bool MipBiasHooked() noexcept;
// One line for the feed's log: the bias, the samplers seen per verdict, twins made, binds swapped.
void DescribeMipBias(char* text, size_t count) noexcept;

// The game's own motion blur and temporal anti-aliasing (V1.8 alpha.9). The game's settings keep them on, since engines
// draw the motion vectors for them, and from the first call on every full-screen-shaped draw on the immediate context
// is judged by how it is wired (live_policy::JudgeEffect, which says what each one reads and writes). The one that is
// to be left out does not run: the picture it reads is copied to its targets (the first must take it; a history
// target takes it too where it can), so what follows reads the picture without it. Nothing else of the game's frame
// changes. The first time each is found it is logged; the temporal anti-aliasing pass's constants are logged over 16
// frames once. The anti-aliasing pass is left out only once this frame's camera offset is known: read from the game's
// view buffer this frame (SetViewRead, ue4view.1), or found in its constants (a pair that repeats with a period:
// live_policy::FindGameJitter) and taken from a period earlier; the capture then reports it (taaLeftOut,
// gameJitterX/Y) for DLSS. DescribeRedirect reports game_blur= and
// game_taa= found/left out.
// Called by the feed every frame; the observer applies it from the next full-screen draw on.
void SetGameEffects(bool leaveOutBlur, bool leaveOutTaa) noexcept;

// ---- Unreal Engine 4's anti-aliasing pass as DLSS's place (V1.8 alpha.29).
// While the feed asks for it (SetTaaEvent) and a handler is set, the game's compute anti-aliasing pass, judged as
// SetGameEffects judges it and with its camera offset known, runs as the game made it and is then handed to the
// handler with what DLSS needs: the picture it read, the part of it the scene fills (from the top-left: all of it at
// 100 % screen percentage, less below), and the image it wrote at its full size. The handler (the bridge's) upscales
// that part with DLSS and writes the result over the image, so everything the frame draws after the pass (Unreal's
// post-processing and interface) works on DLSS's image at the full size. A pass over only part of the picture goes to
// the handler only when it upsamples into all of its image (live_policy::CoversImage: Unreal's temporal upsampling,
// r.TemporalAA.Upsampling=1); otherwise it stays as the game made it. While the event is asked for, the pass is taken
// whatever SetGameEffects says of the anti-aliasing (DLSS only starts running once it has been). The handler runs on
// the game's render thread right after the pass, with nothing of the observer's held; while it runs this frame's
// capture reports the anti-aliasing as left out. False from it: the pass's own image stands, and so does its
// anti-aliasing for the rest of the frame.
struct ColourPass
{
    ID3D11Texture2D* picture = nullptr;       // the picture the pass read (alive for the call)
    uint32_t width = 0, height = 0;           // active part of the input texture
    uint32_t x = 0, y = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // the picture texture's (a typeless one's plain format)
    ID3D11Texture2D* output = nullptr;        // the image the pass wrote at its full size (alive for the call)
    uint32_t outputWidth = 0, outputHeight = 0;
    DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
    // gameprofile.4: `output` is the back buffer itself (live_policy::JudgeDirectEffect). The game leaves a smaller scene
    // in its corner, so the handler fills it whole, by DLSS or without; the formats may differ.
    bool direct = false;
    // taatone.1: the pass writes its 8-bit picture out of sRGB into a float image (live_policy::PassTone::eDecoded,
    // measured): the handler's image has to be written the same way. False: values as the picture stores them.
    bool decodedOutput = false;
};
struct TaaPass : ColourPass {};
// Mixed-format replacement is legal only at a handler that produces the target's
// own format. This never authorizes a copy between these resources.
inline bool SeparateTaaOutput(uint32_t source, uint32_t target) noexcept
{
    return source == DXGI_FORMAT_R11G11B10_FLOAT && target == DXGI_FORMAT_R16G16B16A16_FLOAT;
}
using TaaHandler = bool (*)(const TaaPass& pass) noexcept;
void SetTaaHandler(TaaHandler handler) noexcept;
// globalfix.1: why the handler is not taking this pass (a short code such as "dlss_not_run" or "taa_output_size", a
// string that lives as long as the process), called on its thread before it returns false. The observer's log line says it.
void NoteTaaMiss(const char* why) noexcept;
// Called by the feed every frame: whether the anti-aliasing pass goes to the handler (a DLSS mode is picked).
// `separateOutput`: also a pass of SeparateTaaOutput's formats at the picture's size; `separateScaled` (indiefix.2): one
// that upsamples too, for a handler that makes its image in the output's format at any size (the bridge's).
void SetTaaEvent(bool on, bool requireTrace = false, bool separateOutput = false, bool separateScaled = false) noexcept;
// gameprofile.3: the engine's family (engine_motion::Family), eNone while it is not known: which targets hold no vectors.
void SetMotionFamily(uint32_t family) noexcept;
// gameprofile.4: the engine's own camera offset for the frame being drawn on a screen of this size, in clip units
// (creation_screen::Offset), asked at a direct anti-aliasing pass. Null: none is known.
using CameraOffset = bool (*)(uint32_t width, uint32_t height, float& x, float& y) noexcept;
void SetCameraOffset(CameraOffset source) noexcept;
// gameprofile.6: Creation Engine draws its scene into a part of this screen's size, a pixel short of it each way
// (creation_policy::WholeView): those viewports and scissors of the game's go on whole. (0, 0): none do.
void SetWholeParts(uint32_t width, uint32_t height) noexcept;
// A scriptable camera may never issue the built-in camera event. At a verified
// final scaling draw, hand back one owned view to substitute only for that draw.
using ScaleHandler = bool (*)(const ColourPass&, ID3D11ShaderResourceView**) noexcept;
void SetScaleDraw(ScaleHandler handler, uint32_t width = 0, uint32_t height = 0, bool urp = false) noexcept;
// Only valid inside the scale handler, with the current chain's actual buffer.
bool ScaleIntermediate(ID3D11Texture2D* output, ID3D11Texture2D* back) noexcept;
void PresentedTexture(ID3D11Texture2D* target, Capture* present = nullptr) noexcept;
void MotionAudit(uint64_t key, bool accepted) noexcept;
void DepthAudit(uint64_t key) noexcept;
uint64_t PassLayout() noexcept;

// ---- The game's view buffer as it writes it (ue4view.1). Once the anti-aliasing pass has been found, the sizes of
// the constant buffers it binds are watched: what the game writes into a constant buffer of one of those sizes with
// Map(WRITE_DISCARD) on the immediate context is copied at its Unmap (the hooks on Map and Unmap; nothing of the
// game's call changes). At the pass, the copy of each buffer it has bound, written since the pass ran the frame
// before, is read as Unreal Engine's view buffer (live_policy::ReadUnrealView): where it is found, this frame's own
// camera offset is the one DLSS is given (in place of the finder's, the one a period earlier, which also no longer
// has to be found first) and the capture carries the game's ClipToPrevClip (Capture::camera). Called by the feed
// every frame ([SceneFeed] UnrealView); off, nothing is copied and the finder's offset stands, as before.
void SetViewRead(bool on) noexcept;
// One line for the log: the slot and rows found, passes read, of them with the camera, copies that were old or never
// made, layouts searched again or lost, the offset against the finder's (agreed / differed), copies made and dropped.
void DescribeView(char* text, size_t count) noexcept;

// ---- The game's camera at the scene's depth draws (unityview.1; gamecam.1: any engine, live_policy::FindSceneCameras).
// While on, at each batch of draws into the scene's depth target the vertex shader's constant buffers are looked up in
// what the Map and Unmap hooks copied (their sizes are watched from the first batch on, only the size the frame's camera
// was in once one is picked), and every view-projection matrix in them is counted with the batch's draws, its jitter
// taken out. The camera that drew the most of the frame's depth is the frame's; with the frame before's it gives the
// capture its ClipToPrevClip (Capture::camera, cameraStored). Where the game's anti-aliasing pass tells no camera offset
// (neither Unreal's view buffer nor the pass's constants), the frame's camera's own jitter is the one DLSS is given.
// Called by the feed every frame ([SceneFeed] CameraRead). Off, nothing is read and nothing more is copied for it. A
// long run of frames without a camera is logged (the first times with what the bound buffers hold) and every size is
// watched again; the search never stops.
void SetCameraRead(bool on) noexcept;
// Whether the camera's own jitter may be given to DLSS at the anti-aliasing pass: not while the feed found the camera
// disagreeing with the game's own vectors (live_policy::CameraTrust). Called by the feed every frame.
void SetCameraTrusted(bool trusted) noexcept;
// One line for the log: where the frame's camera was found (buffer bytes, float offset, by columns or rows), batches
// looked at and with a camera, frames with one, of them with ClipToPrevClip, frames with more than one camera,
// ClipToPrevClips refused, batches whose buffers had no copy or no camera, frames looked at since one, reports and
// dumps made, the jitter taken out and the field of view.
void DescribeCamera(char* text, size_t count) noexcept;

// ---- The interface at the window's size (V1.8 alpha.4), for the bridge's scene event (live_bridge.h SceneEvent).
// The colour target the game's draws went to last in this frame (at a scene event: where the camera finished the
// scene). `texture` carries one reference, the caller's. False: no draw to a colour target yet this frame, or its
// last view was not of mip 0 of a plain single-sampled 2D texture.
struct ColourTarget
{
    ID3D11Texture2D* texture = nullptr;
    uint32_t width = 0, height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;       // the texture's
    DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;   // the view's the draws went through
};
bool LastColourTarget(ColourTarget& out) noexcept;

// From here until this frame's CaptureFrame (or CloseRedirect): the camera finished the scene in `camera`, DLSS's image
// of it is in `upscaled` (the size of `target`, the back buffer), and the rest of the game's frame comes next.
//   - Every view of `camera` the game sets for its pixel shader goes on as one of ours of `upscaled` in the same
//     format: the game's own copy of its camera's image to its screen (or to the back buffer) copies DLSS's image,
//     the right way up and through the game's own conversion. The game's views go back into the slots ours still
//     hold when the window closes.
//   - When `camera` is smaller than `target`: the game's screen texture is of `camera`'s size and the back buffer's
//     format family (Unity draws its frame there at its own resolution and stretches it over the back buffer at the
//     end). Its image effects have scratch textures of that size too, so it is known by its part: the one the game's
//     first draw into the back buffer read in the windows before (live_policy::ScreenTexture; the first two windows
//     leave it alone, and show DLSS's image at the smaller size). Every bind of it (mip 0, slot 0, nothing
//     else bound) goes on with a view of ours of the interface texture (the back buffer's size and typeless family)
//     in the same format, and a depth-stencil view of its size with one of ours at the back buffer's (cleared to 1.0
//     and 0 when made; the game's clears of its own are repeated on ours). The viewports and scissor rectangles set
//     meanwhile go on scaled by target / camera, RSGetViewports answers with the game's own, and a colour clear of the
//     screen texture clears the interface texture. Every view of it the game sets for its pixel shader goes on as one
//     of ours of the interface texture, so the game's own stretch over the back buffer copies that texel for texel.
//     Nothing of ours is copied over the finished frame.
//   - Every bind of `camera` itself (mip 0, slot 0, nothing else bound) goes on with a view of ours of `upscaled` in
//     the same format, scaled as above: what the game draws into its camera's image after the scene (Subnautica's
//     interface camera draws its HUD there) lands on DLSS's image at the target's size, which is what the game then
//     reads. A colour clear of it clears DLSS's image.
//   - A bind of either that cannot be redirected closes the window there (LastRedirect().failed): the frame ends as the
//     game draws it.
//   - Every ten seconds the window's binds are logged ("scene window trace", "scene window passes").
// When the window closes the game's own targets, viewports and scissors are put back if ours are on the context, and
// every reference to the three textures is let go (the bridge's back buffer must have none at a ResizeBuffers). False:
// nothing was opened (sizes); the frame goes on untouched.
bool OpenRedirect(ID3D11Texture2D* camera, ID3D11Texture2D* upscaled, ID3D11Texture2D* target) noexcept;
// This frame's window, from its close (CaptureFrame at Present) until EndFrame: whether one opened, closed early (and
// why), how many binds went to the interface texture, how many reads of the camera's image read DLSS's, and whether
// the game's stretch over the back buffer read the interface texture.
struct RedirectOutcome
{
    bool opened = false, failed = false, stretched = false;
    uint32_t binds = 0, cameraBinds = 0, substitutions = 0;   // binds: of the screen texture; cameraBinds: of the camera's image
    const char* why = "";
};
RedirectOutcome LastRedirect() noexcept;
// Closes the window early (before a ResizeBuffers), and lets go of the view LastColourTarget would report too.
void CloseRedirect() noexcept;
// The last finished frame's window for the log: "ui=none", or sizes and what was redirected and left out.
void DescribeRedirect(char* text, size_t count) noexcept;

// One line for the feed's periodic log entry.
void Describe(char* text, size_t count) noexcept;

#if defined(MFG_SCENEFEED_TESTING)
namespace testing
{
// Model a new D3D object occupying a previous history's address.
bool RecycleEffectIdentity(ID3D11Resource* resource) noexcept;
// What the anti-aliasing pass writes is measured again from the next one on (taatone.1).
void ForgetTone() noexcept;
void Reset() noexcept;
}
#endif
}
