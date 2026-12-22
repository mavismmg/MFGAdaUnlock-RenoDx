#pragma once
// SceneFeed live, composer: turns an observer's capture into the two textures a frame generator reads (depth and
// motion vectors of one size), and measures which decoding of the game's velocity texture predicts the image.
//
// DirectX 12 compute only, on the presenting device, recorded into the feed's list. The build embeds the SM5
// programs from shaders/compose.hlsl. The CPU and shaders share shaders/compose_layout.hlsli.
//
// The audit (live_policy.h Audit): each audited frame, the composer reduces the presented image to luma, and for a
// grid of sample points sums |current - previous| ("still") and, for every decoding hypothesis, |current -
// previous sampled where that hypothesis says the pixel came from| ("warped"). The sums go to a small buffer that is
// read back a few frames later, never stalling the queue. A hypothesis that beats "still" by live_policy's margins
// over enough frames is the decoding; until then the motion output is zero vectors.
//
// Scene targets that are stored upside down against the image (live_policy::Hypothesis::flipped, DecideFlip) are
// written the right way up: the generator's depth and motion always lie as the presented image does.
//
// The camera-motion fill (Inputs::fill): where the game's velocity holds nothing (exactly zero), the motion written
// is the camera's own, from the game's own ClipToPrevClip where the observer read it (Inputs::gameCamera, ue4view.1),
// else from a ClipToPrevClip matrix fitted each frame to the vectors the game did write, as the DLSS
// Programming Guide's dense motion vector resolve (3.6.1.1) does with the game's matrix. A frame whose own fit does
// not hold takes the last one that did, for up to 4 frames in a row. A small or held fitted motion is not used when
// the picture says it is clearly worse than "nothing moved" at those places since the frame before; nothing nearer
// the camera than the nearest point the fit kept is filled.
//
// The picture camera (Inputs::motion ePicture, floor.1): a frame without vectors of the game's (no velocity texture,
// or none that passed the audit) gets the camera's motion all the same. The composer measures where a grid of places
// of the picture were in the frame before (a block search on the luma, coarse to fine), fits the same ClipToPrevClip
// to those, with the scene's depth where one was written for the frame and as a camera that only turns where not,
// judges it against the picture as it judges the fill, and writes it on every texel: but where the picture clearly
// stayed put on the screen (Inputs::light: the game's interface, what the camera carries), and, with a depth whose
// direction is known, on what is nearer than the nearest place the fit kept. Its first frame only stores the picture.
//
// The picture's layers (Inputs::layers, flat2d.1): without the scene's depth, the same places also vote on up to six
// motions besides the camera's, and every texel gets the one its own part of the picture bears out: a 2D game's layers,
// each scrolling at its own pace, and its characters. The camera's stands unless another fits clearly better.
#include "live_policy.h"
#include "live_types.h"

namespace scene_feed::compose
{
struct Inputs
{
    const live::SceneCapture* scene = nullptr;     // members may be null
    // The image about to be presented (the chain's current back buffer) and the state it is in. The composer reads
    // it for the audit and puts it back in that state.
    ID3D12Resource* color = nullptr;
    D3D12_RESOURCE_STATES colorState = D3D12_RESOURCE_STATE_PRESENT;
    // Active pixels of a padded scene texture. Both dimensions zero means the complete resource.
    uint32_t colorLeft = 0, colorTop = 0, colorWidth = 0, colorHeight = 0;
    // What to write: live_policy::Decide's verdict. ePicture: the picture camera (above); needs the image.
    live_policy::DepthMode depth = live_policy::DepthMode::eScene;
    live_policy::DepthDirection blankEncoding{}; // FG only, ignored whenever a fresh depth exists
    // MFG Unlock: the convention the depth is published in, where the generator's is fixed (XeFG's context flag):
    // 0 far is 1, 1 far is 0, -1 the game's own.
    int generatorReversed = -1;
    live_policy::MotionSource motion = live_policy::MotionSource::eZero;
    live_policy::Decode decode{};                  // used when motion is eVelocity
    bool depthFlipped = false;                     // the scene's depth has its rows mirrored against the image
    // The image itself is stored upside down against the presented one (live::SceneColor::upsideDown): the outputs
    // are also written with their rows mirrored and the vectors' Y turned (FeedFrame::screenDepth, screenMotion).
    bool screenFlipped = false;
    // The audit: run it this frame against these hypotheses (BuildHypotheses' order is the order of the sums).
    bool audit = false;
    const live_policy::Hypothesis* hypotheses = nullptr;
    uint32_t hypothesisCount = 0;
    // Measure which way up the scene's depth is this frame (live_policy::Orientation; AuditPair::orient comes back
    // through Collect). Needs the image, and a depth capture written for this frame whose direction is known.
    bool orient = false;
    // Fill the places the game left without a vector with the camera's fitted motion ([SceneFeed] CameraFill). Needs
    // motion from the velocity, this frame's depth of known direction, and the image.
    bool fill = false;
    // motionkeep.1, with the fill: where the game left no vector, the camera is fitted to how the picture itself moved
    // there as well (FlowCS, the picture camera's places). A game that writes few vectors on a frame, or none, still
    // gets its camera's motion rather than a frame of zeros.
    bool fillPicture = false;
    // motionkeep.1, with the fill: what the game left without a vector is the world however near (live_policy::
    // WorldNear), as on a frame with the game's own camera. Nearer than the nearest place the fit was seen to hold it
    // moves as that place's depth does (compose.hlsl FilledAt). Else nothing nearer than that is filled.
    bool worldNear = false;
    // With the fill or the picture camera: leave at zero where the picture shows a light the camera carries rather
    // than the ground's motion ([SceneFeed] CarriedLight). Needs the luma of the frame before (the frames the fill is
    // judged on). staymask.1: where the game writes no vectors at all, also what the marks kept from frame to frame say
    // stays put on the screen while the camera moves: the interface, and what the camera carries (compose.hlsl, StayCS).
    bool light = false;
    // With the picture camera, on a frame without the scene's depth or the game's own camera: the picture's layers
    // (above; [SceneFeed] PictureLayers). Needs the luma of the frame before, as the light check does.
    bool layers = false;
    // The scene's depth target was found to hold nothing (live_policy::DepthContents): it is measured (with `orient`)
    // and not used, and the frame is composed as one without the scene's depth.
    bool depthEmpty = false;
    // depthmiss.1: the scene's depth is missing on this frame alone (live_policy::CameraThroughMiss). The picture camera
    // leaves the picture for the next frame and solves nothing: a fit made without the depth is not one for the frames with
    // it, and the frame gets zero vectors and no camera, as the first frame after a reset does.
    bool depthMissed = false;
    // With the fill: where a vector the game wrote disagrees with the camera's fitted motion, keep it, give the
    // camera's motion everywhere, or give it where the picture of the frame before bears the camera out clearly
    // better ([SceneFeed] CameraMotion, live_policy::CameraMotion). Only on surfaces the fill would write (no nearer
    // than the nearest point its fit kept); "judged" needs the luma of the frame before, as the light check does.
    live_policy::CameraMotion cameraMotion = live_policy::CameraMotion::eGame;
    // Take the game's own ClipToPrevClip where the capture has one (SceneCapture::gameCamera, ue4view.1; [SceneFeed]
    // UnrealView; gamecam.1: the camera at the scene's depth draws, CameraRead): the fill uses it in place of a fit, on
    // every place the game left without a vector however near, and whatever the picture says (it is still judged, for
    // the report, and for the feed's trust in it, live_policy::CameraTrust; staymask.1: in a game without vectors on
    // the places alone that do not stay put on the screen); and the
    // generator is given it for this very frame (FeedFrame::camera, cameraAge 0), with or without the fill.
    bool gameCamera = false;
    // gameinputs.6: the picture's own sub-pixel shift from the frame recorded last to this one, in output pixels (+X
    // right, +Y down): where a point sat in that picture minus where it sits in this one, from the jitter each was drawn
    // with (the jitter DLSS is told; live.cpp FrameJitterLocked). Every comparison with the picture before takes it in,
    // and the picture camera takes it out of what it measured. Zero while nothing is jittered.
    float jitterStepX = 0.0f, jitterStepY = 0.0f;
    // optiinput.5: how old (in recorded frames) the newest fit that came back may be and still go to the generator
    // (FeedFrame::cameraKnown); 0 is the composer's own limit. OptiScaler's queue gives the fits back several frames
    // later than the feed's own seats (live_policy::kOptiCameraFitFrames). optiinput.6: set, a camera solved on this
    // frame or the one before is enough; the composer's own rule asks for both (The Forest's fill ran on every other
    // frame on OptiScaler's route, 6 Dec, and no fit ever went over).
    uint32_t cameraFitFrames = 0;
};

// What the camera-motion fill did over the frames whose counts came back (CollectFill adds to it).
struct FillReport
{
    uint32_t frames = 0;          // frames the fill ran on
    uint32_t fitted = 0;          // of them, with a fit of their own that held
    uint32_t held = 0;            // of them, without: the last fit that held stood in (up to 4 frames in a row)
    uint32_t game = 0;            // of them, with the game's own camera in place of a fit (Inputs::gameCamera)
    uint32_t picture = 0;         // of them, the picture camera's (no vectors of the game's; `points` are its places)
    uint32_t judged = 0;          // with a fit (their own or held), judged against the picture of the frame before
    uint32_t used = 0;            // frames the fill was written on
    uint32_t faded = 0;           // of them, fading out as the picture vetoed it (gamecam.1, less than the whole motion)
    uint64_t points = 0;          // the game's vectors the fit read (all frames), and with fillPicture the picture's places
    uint64_t kept = 0;            // those its last round kept (fitted frames)
    double miss = 0.0;            // sum over fitted frames of the kept points' root-mean-square miss, pixels
    double motion = 0.0;          // sum over fitted frames of the kept points' mean fitted motion, pixels
    uint64_t still = 0, moved = 0;   // the judgement's sums (judged frames): luma steps against "nothing moved" and the fit
    uint64_t judgePoints = 0;        // the places those sums are over (camtrust.1: the world's word on the game's camera)
    uint64_t texels = 0, empty = 0, filled = 0;   // output texels; of them without a vector of the game's; of those filled
    uint64_t carried = 0;         // of those, left at zero for a light the camera carries (Inputs::light)
    uint64_t stayed = 0;          // of `carried`, by the marks of what stays put on the screen (staymask.1)
    uint64_t off = 0;             // output texels whose own vector disagreed with the camera's motion (Inputs::cameraMotion)
    uint64_t replaced = 0;        // of those, given the camera's motion
    uint64_t backed = 0;          // of those, where the picture of the frame before bore the camera out (judged frames;
                                  // gamecam.2: with the game's own camera whatever CameraMotion is, its check)
    float nearest = 0.0f;         // the last fitted frame's nearest kept point, as near as the depth says (0 is far)
    uint32_t layered = 0;         // frames the picture's layers were looked for on (Inputs::layers)
    uint64_t layers = 0;          // the layers found on them
    uint64_t layerTexels = 0;     // output texels given a layer's motion rather than the camera's
};

// Device objects (pipelines, a ring of output textures, readback buffers). Called from the presenting thread.
// False: the feed stays off; `why` names the step.
bool Create(ID3D12Device* device, const char*& why) noexcept;
void Destroy() noexcept;
bool Created() noexcept;

// Records this frame's work into `list` and fills `out`. The output size is the captured depth's; without one, the
// velocity's; without either, the image's. False: nothing was recorded and `out` is empty (the reason is logged at
// most once a second).
bool Record(ID3D12GraphicsCommandList* list, const Inputs& in, live::FeedFrame& out) noexcept;

// After the caller executed the list on `queue`: marks the point the audit readback of this frame waits for.
void Submitted(ID3D12CommandQueue* queue) noexcept;

// Sums whose GPU work has finished since the last call, oldest first: the audit's (AuditPair::compared) and the
// depth orientation's. Returns how many were written.
uint32_t Collect(live_policy::AuditPair* pairs, uint32_t capacity) noexcept;

// The fill's counts whose GPU work has finished since the last call, added to `into`. Returns how many frames.
uint32_t CollectFill(FillReport& into) noexcept;

// The previous image is gone (resize, a new velocity target, a pause in presents): the next audited frame only
// stores its luma. Pass false only for an audit interval within a continuous scene.
void ResetHistory(bool resetCamera = true) noexcept;
// depthmiss.1: the camera's fits alone, those on their way back with them. The picture of the frame before stays, so the
// next frame can still be measured against it.
void ForgetCamera() noexcept;
}
