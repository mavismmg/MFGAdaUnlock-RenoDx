#include "compose_layout.hlsli"

// Root: b0 the frame's constants; a table with t0 the captured depth, t1 the captured velocity, t2 the presented
// image, t3 this frame's luma, t4 the previous frame's, u0 depth out, u1 motion out, u2 this frame's luma, u3 the
// audit's sums, u4 and u5 depth and motion out the presented image's way up (Inputs::screenFlipped), u6 the fill's
// buffer; t5 and t6 this frame's coarse luma and the previous frame's, u7 this frame's coarse luma (the picture
// camera); b1 the fill's round (one root constant); s0 a clamped linear sampler.

// The audit's sums (live_policy::AuditPair) over the sample points p of a grid where the velocity texture holds
// something, under p or in the mirrored row (see noData below), in 8-bit luma steps:
//   samples   += 1
//   still     += |now(p) - before(p)|
//   warped[h] += |now(p) - before(p + vector(h, p))|, `before` read bilinearly, vector(h, p) being hypothesis h's
//                reading of the velocity texel that belongs to p (the one under it, or the one in the mirrored row
//                for a hypothesis that takes the texture as upside down), in luma texels, from this frame's place
//                to the last one's
// A hypothesis has nothing to say about a sample point when its marker rule calls the stored value "no data", or
// when p + vector(h, p) lies off the image (where a vector that is not a number ends up too). Such a point adds
// its `still` term to warped[h]: it neither helps nor hurts, and a reading that throws the picture off the screen
// ends level with "nothing moved" instead of looking cheap. Where the picture stands still the right reading and
// "nothing moved" cost the same, so only what moved tells them apart.
//   noData counts the grid points left out of all of the above: both the texel under p and the one in the mirrored
//   row hold nothing, which is stored x and y both exactly 0 (a cleared target, or a camera standing still), or
//   stored x exactly 0 while a hypothesis of the set has the marker rule. Every reading says "nothing moved" there,
//   so the point cannot tell them apart, and counted it would pull every reading towards "nothing moved".
// Which way up the depth is (live_policy::OrientSums), over the same points, with the depth read as stored (way 0)
// and with its rows mirrored (way 1):
//   edges[way] += 1 and steps[way] += the image's luma step across p, where the depth has an edge at p: its two
//                 neighbours to the sides, or the two above and below, differ in nearness by more than ORIENT_EDGE
//                 of the larger
cbuffer Frame : register(b0)
{
    uint4 sizes;                 // output width, height; depth width, height
    uint4 sources;               // velocity width, height; luma width, height
    uint4 modes;                 // x: copy the scene's depth; y: decode the velocity; z: its marker rule; w: hypotheses
    uint4 grid;                  // sample columns, rows; luma texels from one to the next; a hypothesis has a marker rule
    uint4 flips;                 // rows mirrored against the image: x the depth's, y the decoded velocity's;
                                 // z: measure the depth's orientation; w: the depth is reversed (far is 0)
    float4 decode;               // bias x, y; scale x, y to output pixels
    float4 blank;                // x: the depth written when the scene's is not copied; y: write u4 and u5 too;
                                 // z: the camera's fit reads the scene's depth (0: one depth everywhere, a camera
                                 // that only turns); w: which end of the depth is near is known (NearnessOf)
    uint4 fill;                  // x: 1 run the camera-motion fill on the game's vectors, 2 the picture camera (no
                                 // vectors of the game's: the fit is made from FlowCS's places and written on every
                                 // texel); y: with the luma of the frame before to judge it by;
                                 // z: the fill ran on the frame before too (a fit held then may stand in); w: leave
                                 // a light the camera carries at zero (CarriedLight; only with y)
    float4 fillTuning;           // x: the fit's tolerances in pixels scale with this (the output's longer side / 3840);
                                 // y: where the game's vector disagrees with the camera's motion (CameraMotion):
                                 // 0 keep it, 1 the camera's motion, 2 the camera's where the picture bears it out;
                                 // zw: the picture's own jitter step in output pixels (JitterStep)
    uint4 flow;                  // the picture camera's coarse luma: x, y its size; z luma texels to one of its texels
    float4 gameCamera[3];        // the game's own ClipToPrevClip's 11 coefficients (GameCameraCS), FeedFrame::camera's
    uint4 origins;           // depth and motion offsets in allocation texels
    uint4 pictureRect;       // left, top, active width, active height
    float4 pictureScale;     // inverse allocation size
    float4 hypothesis[MAX_HYPOTHESES];       // bias x, y; scale x, y to luma texels
    uint4 hypothesisFlags[MAX_HYPOTHESES];   // x: a stored x of exactly 0 is "no data"; y: the rows are mirrored
};
Texture2D<float> sceneDepth : register(t0);
Texture2D<float4> sceneVelocity : register(t1);
Texture2D<float4> image : register(t2);
Texture2D<float> lumaNow : register(t3);
Texture2D<float> lumaBefore : register(t4);
RWTexture2D<float> depthOut : register(u0);
RWTexture2D<float2> motionOut : register(u1);
RWTexture2D<float> lumaOut : register(u2);
RWByteAddressBuffer sums : register(u3);
RWTexture2D<float> depthScreenOut : register(u4);
RWTexture2D<float2> motionScreenOut : register(u5);
RWByteAddressBuffer fillState : register(u6);
Texture2D<float> coarseNow : register(t5);
Texture2D<float> coarseBefore : register(t6);
RWTexture2D<float> coarseOut : register(u7);
SamplerState linearClamp : register(s0);
cbuffer FillRound : register(b1)   // not "Pass": a reserved word of HLSL's effect syntax, in any case
{
    uint iteration;              // the fill's round: FitCS and SolveCS
};

// The texel of a source texture under the centre of texel `at` of a `size` texture: texel for texel when the two
// have one size.
uint2 Matching(uint2 at, uint2 size, uint2 sourceSize)
{
    return min(((at * 2u + 1u) * sourceSize) / (size * 2u), sourceSize - 1u);
}

// gameinputs.6: the picture's own sub-pixel shift from the frame before to this one (where a point sat then minus
// where it sits now), in luma texels: the jitter the mod moves the game's view by while DLSS runs, or the game's own
// where its anti-aliasing is left out or its upscaler call gave it (live.cpp FrameJitterLocked, the jitter DLSS is
// told; fillTuning.zw holds it in output pixels). The game's vectors and the fitted camera move a point as if no
// picture were jittered, so a point of this picture sat at here + motion + this in the picture before, and a picture
// that stood still stood still by this much. Every comparison with the picture before takes it in, and the picture
// camera takes it out of what it measured (FitCS): without it the camera's fit read the jitter itself as the camera
// moving (XCOM 2 on gameinputs.6, 6 Dec: 0.6 px every frame with the camera still) and DLSS, on those vectors, shook
// the whole picture. Zero while nothing is jittered, and then every read is the exact one it was before.
float2 JitterStep()
{
    return fillTuning.zw * float2(sources.zw) / float2(sizes.xy);
}
// The picture before at luma texel `texel`, moved by `jitter` luma texels.
float LumaBeforeAt(int2 texel, float2 jitter)
{
    return all(jitter == 0.0) ? lumaBefore.Load(int3(texel, 0))
        : lumaBefore.SampleLevel(linearClamp, (float2(texel) + 0.5 + jitter) / float2(sources.zw), 0.0);
}

// ---- the camera-motion fill
// Some games write vectors only for what moves of itself and leave the rest of the scene at exactly zero, also while
// the camera moves; a generator then holds that part of the picture still, and it smears. The DLSS Programming Guide
// (3.6.1.1, "dense motion vector resolve") fills such pixels with the camera's motion from the depth and the
// camera's ClipToPrevClip. Without the game's matrices the fill finds that matrix from the vectors the game did
// write: a point at NDC (x, y) (y up) with depth d whose vector puts it at (x', y') a frame ago obeys
//     x' (m30 x + m31 y + m32 d + 1) = m00 x + m01 y + m02 d + m03, and the same for y' with m10 to m13,
// linear in the eleven unknowns (m33 = 1). Four rounds: every point with a vector (which gives the points' mean
// nearness); then only those no nearer than FAR_SHARE times that mean, because what the camera carries (the player's
// hands) is the nearest thing in the picture, moves with the camera rather than with the world, and can outnumber
// the world's points when it covers the ground that carries most of the game's vectors (alpha.13 in Subnautica,
// 14 Nov: the hands, nearness 0.42, among the kept points and the fit following them); then those within 4 pixels
// (or a quarter of their motion) of that fit, or of the first one when the far points alone do not hold; then within
// 1.5 pixels (or 8 %) of the third. What moves of itself, or with the camera, misses the fit and is left out of it.
#define FAR_SHARE 1.5
// A fit holds on at least FIT_MIN_POINTS points whose NDC x and y each vary by FIT_MIN_SPREAD or more (a standard
// deviation of about a sixth of the screen): Subnautica looking over distant ground keeps few (alpha.14, 14 Nov).
#define FIT_MIN_POINTS 64.0
#define FIT_MIN_SPREAD 0.025
#define FIT_RIDGE 1e-4
#define JUDGE_MIN_POINTS 64u
// The frame's counts in the fill's buffer: the nearest point the last round kept (its NearnessOf), output texels
// filled and found empty, JudgeCS's points and sums, this frame's decision and the last one's, whether this frame
// took the last fit that held, and output texels left at zero for a light the camera carries (CarriedLight).
#define FILL_NEAREST ((COUNTS_WORD + 0u) * 4u)
#define FILL_FILLED ((COUNTS_WORD + 1u) * 4u)
#define FILL_EMPTY ((COUNTS_WORD + 2u) * 4u)
#define FILL_POINTS ((COUNTS_WORD + 3u) * 4u)
#define FILL_STILL ((COUNTS_WORD + 4u) * 4u)
#define FILL_MOVED ((COUNTS_WORD + 5u) * 4u)
#define FILL_ON ((COUNTS_WORD + 6u) * 4u)
#define FILL_WAS_ON ((COUNTS_WORD + 7u) * 4u)
#define FILL_HELD ((COUNTS_WORD + 8u) * 4u)
#define FILL_CARRIED ((COUNTS_WORD + 9u) * 4u)
#define FILL_OFF ((COUNTS_WORD + 10u) * 4u)
#define FILL_REPLACED ((COUNTS_WORD + 11u) * 4u)
// This frame's camera is the game's own (GameCameraCS), not a fit.
#define FILL_GAME ((COUNTS_WORD + 12u) * 4u)
// This frame ran the picture camera (fill.x == 2): no vectors of the game's.
#define FILL_PICTURE ((COUNTS_WORD + 13u) * 4u)
// gamecam.1: the share of the camera's motion written this frame (as a float): 1 while the fill is on as it was; less on
// the FADE_FRAMES frames over which a fill that was on and is vetoed fades out (FADE_STEP of them so far), rather than
// leaving the whole picture at zero for a frame (the pulse a slowing camera brought, Subnautica on unityview.1).
#define FILL_FADE ((COUNTS_WORD + 14u) * 4u)
// gamecam.2: of FILL_OFF, the texels where the picture of the frame before bears the camera out (judged frames), counted
// whatever CameraMotion does with them: FillReport::backed, the check of the game's own camera.
#define FILL_BACKED ((COUNTS_WORD + 15u) * 4u)
#define FADE_STEP ((LAST_WORD + 16u) * 4u)
#define FADE_FRAMES 4u
// The last fit that held, kept from frame to frame (LAST_WORD on): its 11 coefficients, its mean motion, whether
// there is one, the frames since, and its nearest kept point. A frame whose own fit does not hold takes it for up to
// HOLD_FRAMES frames in a row. The picture can veto a fitted motion smaller than VETO_REACH pixels (of a 3840-wide
// output) and a held one; a larger fresh fit stands.
#define LAST_REACH ((LAST_WORD + 11u) * 4u)
#define LAST_VALID ((LAST_WORD + 12u) * 4u)
#define LAST_AGE ((LAST_WORD + 13u) * 4u)
#define LAST_NEAREST ((LAST_WORD + 14u) * 4u)
// A few frames only: a held fit is the camera's motion of a frame or more ago, and held over many frames it stands for
// a motion that has since changed, frame after frame (alpha.13 held up to 30: the smear flickered on and off).
#define HOLD_FRAMES 4u
#define VETO_REACH 8.0
// Frames in a row the picture has to disagree before a small fresh fit that is on goes off. The game's own sub-pixel
// camera offset makes the picture's word on a small motion unsure, frame by frame (alpha.14, 14 Nov: 13 to 18 % of
// frames vetoed at 3 to 4 pixels of motion, the fill switching on and off with them).
#define VETO_FRAMES 8u
#define VETO_RUN ((LAST_WORD + 15u) * 4u)

// The scene's depth under output texel `at` (with modes.x).
float SceneDepthAt(uint2 at)
{
    uint2 source = Matching(at, sizes.xy, sizes.zw);
    if (flips.x != 0u)
        source.y = sizes.w - 1u - source.y;
    return sceneDepth.Load(int3(source + origins.xy, 0));
}

// What the game's velocity texture stores under output texel `at` (with modes.y).
float2 StoredAt(uint2 at)
{
    uint2 source = Matching(at, sizes.xy, sources.xy);
    if (flips.y != 0u)
        source.y = sources.y - 1u - source.y;
    return sceneVelocity.Load(int3(source + origins.zw, 0)).xy;
}

// The game wrote nothing here: both values exactly 0, or an x of exactly 0 under the marker rule.
bool StoredEmpty(float2 stored)
{
    return stored.x == 0.0 && (modes.z != 0u || stored.y == 0.0);
}

// Output texel `at` in NDC, y up.
float2 Ndc(uint2 at)
{
    return float2((float(at.x) + 0.5) / float(sizes.x) * 2.0 - 1.0, 1.0 - (float(at.y) + 0.5) / float(sizes.y) * 2.0);
}

// How near the camera a depth is, growing towards it whichever way the game's depth runs. Where that is not known
// (the picture camera on a depth of unknown direction, or on none) everything is taken as equally far: no surface is
// held back as nearer than the fit's points.
float NearnessOf(float depth)
{
    if (blank.w == 0.0)
        return 0.0;
    return flips.w != 0u ? depth : 1.0 - depth;
}

bool ModelHolds(uint fit)
{
    return fillState.Load((fit * MODEL_WORDS + 11u) * 4u) != 0u;
}

// The motion fit `fit` gives a point of the output, in output pixels from this frame's place to the last one's, +Y
// down. False where the point has no place in front of the previous camera, or the motion is no use to anyone.
bool Predict(uint fit, float2 ndc, float depth, out float2 motion)
{
    motion = float2(0.0, 0.0);
    float m[11];
    [unroll] for (uint k = 0u; k < 11u; ++k)
        m[k] = asfloat(fillState.Load((fit * MODEL_WORDS + k) * 4u));
    const float w = m[8] * ndc.x + m[9] * ndc.y + m[10] * depth + 1.0;
    if (!(w > 1e-4))
        return false;
    const float2 previous = float2(m[0] * ndc.x + m[1] * ndc.y + m[2] * depth + m[3],
        m[4] * ndc.x + m[5] * ndc.y + m[6] * depth + m[7]) / w;
    motion = float2(previous.x - ndc.x, ndc.y - previous.y) * float2(sizes.xy) * 0.5;
    return abs(motion.x) < float(sizes.x) && abs(motion.y) < float(sizes.y);
}

// A light the camera carries (the seaglide's lamps in Subnautica, 14 Nov): the patch it lights stays where it is on
// the screen while the ground under it moves, and so does the glow of its beam in the water. The camera's motion
// written there carries the patch's edge along in every generated frame, and the next real frame puts it back: a
// smear the size of the motion between real frames. Over the 3x3 luma texels around output texel `at`, the picture
// of the frame before is compared with this one where it is ("still") and where `motion` says it was ("moved"): a
// texel whose picture clearly stayed put keeps its zero. Where the ground's own pattern moves, "moved" matches and
// the fill stands; where nothing tells them apart (flat water, fog), it stands too.
#define LIGHT_SHARE 0.5
#define LIGHT_STEPS 4.0
bool CarriedLight(uint2 at, float2 motion)
{
    const float2 lumaSize = float2(sources.zw);
    const int2 centre = int2(Matching(at, sizes.xy, sources.zw));
    const int2 last = int2(sources.zw) - 1;
    const float2 jitter = JitterStep();
    const float2 shift = motion * lumaSize / float2(sizes.xy) + jitter;
    const float2 from = float2(centre) + 0.5 + shift;
    // Where it came from is off the picture: nothing to compare.
    if (from.x < 0.0 || from.y < 0.0 || from.x > lumaSize.x || from.y > lumaSize.y)
        return false;
    float still = 0.0, moved = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 texel = clamp(centre + int2(dx, dy), int2(0, 0), last);
            const float now = lumaNow.Load(int3(texel, 0));
            still += abs(now - LumaBeforeAt(texel, jitter));
            moved += abs(now - lumaBefore.SampleLevel(linearClamp, (float2(texel) + 0.5 + shift) / lumaSize, 0.0));
        }
    }
    still *= 255.0 / 9.0;
    moved *= 255.0 / 9.0;
    return still < LIGHT_SHARE * moved && moved - still >= LIGHT_STEPS;
}

// Where a vector the game wrote disagrees with the camera's motion (CameraMotion=judged): over the 3x3 luma texels
// around output texel `at`, the picture of the frame before is compared with this one where the camera's motion says
// it was ("fitted") and where the game's vector says it was ("own"). The camera's motion is given only where it
// matches clearly better. A figure that really moves matches its own vector better and keeps it; where nothing tells
// them apart (a flat surface, the place off the picture either way) the game's vector stands too.
#define VECTOR_SHARE 0.5
#define VECTOR_STEPS 4.0
bool PictureBacksCamera(uint2 at, float2 fitted, float2 own)
{
    const float2 lumaSize = float2(sources.zw);
    const int2 centre = int2(Matching(at, sizes.xy, sources.zw));
    const int2 last = int2(sources.zw) - 1;
    const float2 toLuma = lumaSize / float2(sizes.xy);
    const float2 jitter = JitterStep();
    const float2 fromFitted = float2(centre) + 0.5 + fitted * toLuma + jitter;
    const float2 fromOwn = float2(centre) + 0.5 + own * toLuma + jitter;
    if (any(fromFitted < 0.0) || any(fromFitted > lumaSize) || any(fromOwn < 0.0) || any(fromOwn > lumaSize))
        return false;
    float byFitted = 0.0, byOwn = 0.0;
    [unroll] for (int dy = -1; dy <= 1; ++dy)
    {
        [unroll] for (int dx = -1; dx <= 1; ++dx)
        {
            const int2 texel = clamp(centre + int2(dx, dy), int2(0, 0), last);
            const float now = lumaNow.Load(int3(texel, 0));
            const float2 here = float2(texel) + 0.5;
            byFitted += abs(now - lumaBefore.SampleLevel(linearClamp, (here + fitted * toLuma + jitter) / lumaSize, 0.0));
            byOwn += abs(now - lumaBefore.SampleLevel(linearClamp, (here + own * toLuma + jitter) / lumaSize, 0.0));
        }
    }
    byFitted *= 255.0 / 9.0;
    byOwn *= 255.0 / 9.0;
    return byFitted < VECTOR_SHARE * byOwn && byOwn - byFitted >= VECTOR_STEPS;
}

// ---- the composing pass
groupshared uint composeFilled, composeEmpty, composeCarried, composeOff, composeReplaced, composeBacked;

[numthreads(8, 8, 1)]
void ComposeCS(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex)
{
    if (index == 0u)
    {
        composeFilled = 0u;
        composeEmpty = 0u;
        composeCarried = 0u;
        composeOff = 0u;
        composeReplaced = 0u;
        composeBacked = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    if (id.x < sizes.x && id.y < sizes.y)
    {
        float depth = blank.x;
        if (modes.x != 0u)
            depth = SceneDepthAt(id.xy);
        if (flow.w != 0u)
            depth = 1.0 - depth;   // MFG Unlock: the generator's convention (Inputs::generatorReversed)
        depthOut[id.xy] = depth;

        float2 motion = float2(0.0, 0.0);
        // gamecam.1: the share of the camera's motion written (FILL_FADE).
        const float fade = fill.x != 0u ? asfloat(fillState.Load(FILL_FADE)) : 1.0;
        if (modes.y != 0u)
        {
            const float2 stored = StoredAt(id.xy);
            const float2 pixels = (stored - decode.xy) * decode.zw;
            // A vector as long as the screen, or one that is not a number, is nothing a generator can use.
            if ((modes.z == 0u || stored.x != 0.0) && abs(pixels.x) < float(sizes.x) && abs(pixels.y) < float(sizes.y))
                motion = pixels;
            // Where the game wrote nothing: the camera's fitted motion, when DecideCS took it this frame, on surfaces
            // no nearer than the nearest point the fit kept. Nearer than that is what the camera carries (a cockpit,
            // a tool in hand), and it keeps its zero; so does a patch lit by a light the camera carries (fill.w).
            if (fill.x != 0u && StoredEmpty(stored))
            {
                uint was;
                InterlockedAdd(composeEmpty, 1u, was);
                if (fillState.Load(FILL_ON) != 0u && NearnessOf(depth) <= asfloat(fillState.Load(FILL_NEAREST)))
                {
                    float2 fitted;
                    if (Predict(FIT_ROUNDS - 1u, Ndc(id.xy), depth, fitted))
                    {
                        if (fill.w != 0u && CarriedLight(id.xy, fitted))
                            InterlockedAdd(composeCarried, 1u, was);
                        else
                        {
                            motion = fitted * fade;
                            InterlockedAdd(composeFilled, 1u, was);
                        }
                    }
                }
            }
            // Where the game wrote a vector that disagrees with the camera's motion (by more than the fit's last round
            // lets a point of its own miss), on a surface the fill would write: CameraMotion (fillTuning.y) keeps it,
            // gives the camera's motion everywhere, or gives it where the picture of the frame before bears the camera
            // out (judged frames only, fill.y). gamecam.2: with the game's own camera (FILL_GAME) they are counted
            // whatever CameraMotion does, and those the picture bears out apart (FILL_BACKED): the camera's check.
            else if (fill.x != 0u && (fillTuning.y > 0.5 || fillState.Load(FILL_GAME) != 0u) && fillState.Load(FILL_ON) != 0u
                && fade >= 1.0 && NearnessOf(depth) <= asfloat(fillState.Load(FILL_NEAREST)))
            {
                float2 fitted;
                if (Predict(FIT_ROUNDS - 1u, Ndc(id.xy), depth, fitted)
                    && distance(motion, fitted) >= max(1.5 * fillTuning.x, 0.08 * length(fitted)))
                {
                    uint was;
                    InterlockedAdd(composeOff, 1u, was);
                    bool backed = false;
                    if (fill.y != 0u)
                        backed = PictureBacksCamera(id.xy, fitted, motion);
                    if (backed)
                        InterlockedAdd(composeBacked, 1u, was);
                    if (fillTuning.y > 0.5 && (fillTuning.y < 1.5 || backed))
                    {
                        motion = fitted;
                        InterlockedAdd(composeReplaced, 1u, was);
                    }
                }
            }
        }
        // The picture camera: no vector of the game's anywhere. The camera's solved motion on every surface no nearer
        // than the nearest place its fit kept, but where the picture clearly stayed put on the screen (the game's
        // interface, what the camera carries; fill.w), which keeps its zero.
        else if (fill.x == 2u)
        {
            uint was;
            InterlockedAdd(composeEmpty, 1u, was);
            if (fillState.Load(FILL_ON) != 0u && NearnessOf(depth) <= asfloat(fillState.Load(FILL_NEAREST)))
            {
                float2 fitted;
                if (Predict(FIT_ROUNDS - 1u, Ndc(id.xy), depth, fitted))
                {
                    if (fill.w != 0u && CarriedLight(id.xy, fitted))
                        InterlockedAdd(composeCarried, 1u, was);
                    else
                    {
                        motion = fitted * fade;
                        InterlockedAdd(composeFilled, 1u, was);
                    }
                }
            }
        }
        motionOut[id.xy] = motion;
        // The presented image's way up: this row is that image's mirrored row, and a vector down there points up.
        if (blank.y != 0.0)
        {
            const uint2 turned = uint2(id.x, sizes.y - 1u - id.y);
            depthScreenOut[turned] = depth;
            motionScreenOut[turned] = float2(motion.x, -motion.y);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (index == 0u && fill.x != 0u)
    {
        uint was;
        fillState.InterlockedAdd(FILL_FILLED, composeFilled, was);
        fillState.InterlockedAdd(FILL_EMPTY, composeEmpty, was);
        fillState.InterlockedAdd(FILL_CARRIED, composeCarried, was);
        fillState.InterlockedAdd(FILL_OFF, composeOff, was);
        fillState.InterlockedAdd(FILL_REPLACED, composeReplaced, was);
        fillState.InterlockedAdd(FILL_BACKED, composeBacked, was);
    }
}

// ---- the picture's luma, and the audit
[numthreads(8, 8, 1)]
void LumaCS(uint3 id : SV_DispatchThreadID)
{
    // The audit's sums start every frame at zero, and this pass runs before it.
    if (id.x == 0u && id.y == 0u)
    {
        for (uint word = 0u; word < SUM_WORDS; ++word)
            sums.Store(word * 4u, 0u);
    }
    if (id.x >= sources.z || id.y >= sources.w)
        return;
    // Half the image's size: the sampler averages the four pixels under a luma texel.
    const float2 uv = (float2(id.xy) + 0.5) / float2(sources.zw);
    // Clamp to centres inside the active rectangle so bilinear filtering never samples padding.
    const float2 pos = float2(pictureRect.xy) + clamp(uv * float2(pictureRect.zw), 0.5, float2(pictureRect.zw) - 0.5);
    const float3 colour = image.SampleLevel(linearClamp, pos * pictureScale.xy, 0.0).rgb;
    lumaOut[id.xy] = saturate(dot(colour, float3(0.2126, 0.7152, 0.0722)));
}

// How near the camera the surface under a luma texel is, on a scale that grows towards the camera whichever way
// the game's depth runs: the depth texel under it, or the one in the mirrored row.
float Nearness(int2 lumaTexel, bool mirrored)
{
    uint2 at = Matching(uint2(lumaTexel), sources.zw, sizes.zw);
    if (mirrored)
        at.y = sizes.w - 1u - at.y;
    const float depth = sceneDepth.Load(int3(at + origins.xy, 0));
    return flips.w != 0u ? depth : 1.0 - depth;
}

bool DepthEdge(float one, float other)
{
    return abs(one - other) > ORIENT_EDGE * max(max(one, other), 1e-7);
}

// One thread takes a block of AUDIT_BLOCK x AUDIT_BLOCK sample points and adds its sums to the buffer once.
[numthreads(8, 8, 1)]
void AuditCS(uint3 id : SV_DispatchThreadID)
{
    const uint2 first = id.xy * AUDIT_BLOCK;
    if (first.x >= grid.x || first.y >= grid.y)
        return;
    const uint2 last = min(first + AUDIT_BLOCK, grid.xy);
    const float2 lumaSize = float2(sources.zw);
    const int2 lumaLast = int2(sources.zw) - 1;
    const uint count = min(modes.w, uint(MAX_HYPOTHESES));
    uint samples = 0u;
    uint noData = 0u;
    uint still = 0u;
    uint edges[2] = {0u, 0u};
    uint steps[2] = {0u, 0u};
    uint warped[MAX_HYPOTHESES];
    [loop] for (uint zero = 0u; zero < uint(MAX_HYPOTHESES); ++zero)
        warped[zero] = 0u;
    [loop] for (uint gy = first.y; gy < last.y; ++gy)
    {
        [loop] for (uint gx = first.x; gx < last.x; ++gx)
        {
            const uint2 texel = uint2(gx, gy) * grid.z + (grid.z >> 1u);
            const float now = lumaNow.Load(int3(texel, 0)) * 255.0;
            if (flips.z != 0u)
            {
                const int2 here = int2(texel);
                const int2 left = int2(max(here.x - 1, 0), here.y);
                const int2 right = int2(min(here.x + 1, lumaLast.x), here.y);
                const int2 above = int2(here.x, max(here.y - 1, 0));
                const int2 below = int2(here.x, min(here.y + 1, lumaLast.y));
                const float spread = abs(lumaNow.Load(int3(right, 0)) - lumaNow.Load(int3(left, 0)))
                    + abs(lumaNow.Load(int3(below, 0)) - lumaNow.Load(int3(above, 0)));
                const uint rise = uint(spread * 255.0 + 0.5);
                [unroll] for (uint way = 0u; way < 2u; ++way)
                {
                    const bool turned = way != 0u;
                    if (DepthEdge(Nearness(left, turned), Nearness(right, turned))
                        || DepthEdge(Nearness(above, turned), Nearness(below, turned)))
                    {
                        edges[way] += 1u;
                        steps[way] += rise;
                    }
                }
            }
            if (count != 0u)
            {
                const float before = LumaBeforeAt(int2(texel), JitterStep()) * 255.0;
                const uint same = uint(abs(now - before) + 0.5);
                const float2 upright = sceneVelocity.Load(int3(Matching(texel, sources.zw, sources.xy) + origins.zw, 0)).xy;
                const uint2 opposite = uint2(texel.x, sources.w - 1u - texel.y);
                const float2 mirrored = sceneVelocity.Load(int3(Matching(opposite, sources.zw, sources.xy) + origins.zw, 0)).xy;
                const bool uprightEmpty = upright.x == 0.0 && (grid.w != 0u || upright.y == 0.0);
                const bool mirroredEmpty = mirrored.x == 0.0 && (grid.w != 0u || mirrored.y == 0.0);
                if (uprightEmpty && mirroredEmpty)
                {
                    noData += 1u;
                }
                else
                {
                    samples += 1u;
                    still += same;
                    const float2 centre = float2(texel) + 0.5;
                    [loop] for (uint h = 0u; h < count; ++h)
                    {
                        const float2 stored = hypothesisFlags[h].y != 0u ? mirrored : upright;
                        uint cost = same;
                        if (stored.x != 0.0 || hypothesisFlags[h].x == 0u)
                        {
                            const float2 source = centre + (stored - hypothesis[h].xy) * hypothesis[h].zw + JitterStep();
                            if (source.x >= 0.0 && source.y >= 0.0 && source.x <= lumaSize.x && source.y <= lumaSize.y)
                                cost = uint(abs(now - lumaBefore.SampleLevel(linearClamp, source / lumaSize, 0.0) * 255.0) + 0.5);
                        }
                        warped[h] += cost;
                    }
                }
            }
        }
    }
    uint was;
    sums.InterlockedAdd(0u, samples, was);
    sums.InterlockedAdd(4u, noData, was);
    sums.InterlockedAdd(8u, still, was);
    if (flips.z != 0u)
    {
        sums.InterlockedAdd(16u, edges[0], was);
        sums.InterlockedAdd(20u, steps[0], was);
        sums.InterlockedAdd(24u, edges[1], was);
        sums.InterlockedAdd(28u, steps[1], was);
    }
    [loop] for (uint slot = 0u; slot < count; ++slot)
        sums.InterlockedAdd(HYPOTHESIS_WORD * 4u + slot * 4u, warped[slot], was);
}

// ---- the picture camera (floor.1): how the picture itself moved
// A game that draws no vectors, or none the audit could prove, still shows how its camera moved: the picture moved.
// CoarseCS reduces this frame's luma to a coarse level, flow.z luma texels to a texel each way. FlowCS finds, for a
// grid of FLOW_COLUMNS x FLOW_ROWS places, where the block of picture around each was a frame ago: on the coarse
// level at every whole texel within FLOW_REACH texels (a sixteenth of the picture's width each way), then on the luma
// around that, to a fraction of a luma texel. A place tells nothing, and is left out, when its block has too little
// in it to tell one place from the next (flat sky, fog), when its best match is hardly better than the others, or
// when its best match lies on the edge of what was searched or of the picture (it moved further, or came from off
// the picture, and the best found is only the nearest thing to it). FitCS then fits the camera
// to the places left as it fits it to a game's vectors: its rounds drop what does not move with the camera, the
// game's interface and whatever the camera carries among it.
#define FLOW_BLOCK 8
#define FLOW_REACH 8
// A block's texels differ from their mean by at least this much on average, in 8-bit luma steps.
#define FLOW_MIN_TEXTURE 1.5
// The best match costs at most this share of the mean cost over every place searched.
#define FLOW_MAX_SHARE 0.6

[numthreads(8, 8, 1)]
void CoarseCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= flow.x || id.y >= flow.y)
        return;
    const uint2 first = id.xy * flow.z;
    float total = 0.0;
    [loop] for (uint y = 0u; y < flow.z; ++y)
    {
        [loop] for (uint x = 0u; x < flow.z; ++x)
            total += lumaNow.Load(int3(min(first + uint2(x, y), sources.zw - 1u), 0));
    }
    coarseOut[id.xy] = total / float(flow.z * flow.z);
}

// The first coarse texel of flow place `place`'s block: the block lies around the place and inside the level.
int2 FlowOrigin(uint2 place)
{
    const float2 centre = (float2(place) + 0.5) / float2(FLOW_COLUMNS, FLOW_ROWS) * float2(flow.xy);
    return clamp(int2(centre) - FLOW_BLOCK / 2, int2(0, 0), int2(flow.xy) - FLOW_BLOCK);
}

// The middle of that block, in luma texels: the place the measured motion belongs to.
float2 FlowCentre(uint2 place)
{
    return float2(FlowOrigin(place) + FLOW_BLOCK / 2) * float(flow.z);
}

// What the block at `origin` costs against the frame before moved by `shift` coarse texels: the sum of the luma
// differences, or -1 where the moved block leaves the level.
float CoarseCost(int2 origin, int2 shift)
{
    const int2 moved = origin + shift;
    if (moved.x < 0 || moved.y < 0 || moved.x + FLOW_BLOCK > int(flow.x) || moved.y + FLOW_BLOCK > int(flow.y))
        return -1.0;
    float cost = 0.0;
    [loop] for (int y = 0; y < FLOW_BLOCK; ++y)
    {
        [loop] for (int x = 0; x < FLOW_BLOCK; ++x)
            cost += abs(coarseNow.Load(int3(origin + int2(x, y), 0)) - coarseBefore.Load(int3(moved + int2(x, y), 0)));
    }
    return cost;
}

// The same on the luma: the block's FLOW_BLOCK x FLOW_BLOCK luma texels at the middles of its coarse texels, against
// the frame before moved by `shift` luma texels.
float FineCost(int2 origin, int2 shift)
{
    const int pitch = int(flow.z);
    const int2 first = origin * pitch + pitch / 2 + shift;
    const int2 last = first + (FLOW_BLOCK - 1) * pitch;
    if (first.x < 0 || first.y < 0 || last.x >= int(sources.z) || last.y >= int(sources.w))
        return -1.0;
    float cost = 0.0;
    [loop] for (int y = 0; y < FLOW_BLOCK; ++y)
    {
        [loop] for (int x = 0; x < FLOW_BLOCK; ++x)
        {
            const int2 texel = origin * pitch + pitch / 2 + int2(x, y) * pitch;
            cost += abs(lumaNow.Load(int3(texel, 0)) - lumaBefore.Load(int3(texel + shift, 0)));
        }
    }
    return cost;
}

// Where between whole texels the cost is least, from the least cost and its two neighbours: the costs are sums of
// absolute differences, which fall and rise in straight lines to either side of the true place. Nothing where the
// least cost is next to nothing beside them (a match that is exact as it stands).
float Between(float before, float least, float after)
{
    const float larger = max(before, after);
    if (!(larger > least) || least < 0.05 * min(before, after))
        return 0.0;
    return clamp(0.5 * (before - after) / (larger - least), -0.5, 0.5);
}

[numthreads(8, 8, 1)]
void FlowCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= FLOW_COLUMNS || id.y >= FLOW_ROWS)
        return;
    const uint word = (FLOW_WORD + (id.y * FLOW_COLUMNS + id.x) * 3u) * 4u;
    fillState.Store(word, 0u);
    fillState.Store(word + 4u, 0u);
    fillState.Store(word + 8u, 0u);
    const int2 origin = FlowOrigin(id.xy);

    // Enough in the block to tell one place from the next.
    float mean = 0.0;
    [loop] for (int my = 0; my < FLOW_BLOCK; ++my)
    {
        [loop] for (int mx = 0; mx < FLOW_BLOCK; ++mx)
            mean += coarseNow.Load(int3(origin + int2(mx, my), 0));
    }
    mean /= float(FLOW_BLOCK * FLOW_BLOCK);
    float variety = 0.0;
    [loop] for (int ty = 0; ty < FLOW_BLOCK; ++ty)
    {
        [loop] for (int tx = 0; tx < FLOW_BLOCK; ++tx)
            variety += abs(coarseNow.Load(int3(origin + int2(tx, ty), 0)) - mean);
    }
    if (!(variety * 255.0 / float(FLOW_BLOCK * FLOW_BLOCK) >= FLOW_MIN_TEXTURE))
        return;

    // The coarse level: every whole texel within reach.
    float least = -1.0, total = 0.0, searched = 0.0;
    int2 shift = int2(0, 0);
    [loop] for (int sy = -FLOW_REACH; sy <= FLOW_REACH; ++sy)
    {
        [loop] for (int sx = -FLOW_REACH; sx <= FLOW_REACH; ++sx)
        {
            const float cost = CoarseCost(origin, int2(sx, sy));
            if (cost < 0.0)
                continue;
            total += cost;
            searched += 1.0;
            if (least < 0.0 || cost < least)
            {
                least = cost;
                shift = int2(sx, sy);
            }
        }
    }
    if (least < 0.0 || searched < 9.0 || !(least <= FLOW_MAX_SHARE * total / searched) || abs(shift.x) == FLOW_REACH
        || abs(shift.y) == FLOW_REACH)
        return;
    // A neighbour on every side: a best match against the level's edge is where the search ran out, not where the
    // block was.
    const float4 beside = float4(CoarseCost(origin, shift + int2(-1, 0)), CoarseCost(origin, shift + int2(1, 0)),
        CoarseCost(origin, shift + int2(0, -1)), CoarseCost(origin, shift + int2(0, 1)));
    if (min(min(beside.x, beside.y), min(beside.z, beside.w)) < 0.0)
        return;
    const float2 coarse = float2(shift) + float2(Between(beside.x, least, beside.y), Between(beside.z, least, beside.w));

    // The luma: around the coarse answer, as far as that can be off (a quarter of a coarse texel, and one over).
    const int2 around = int2(round(coarse * float(flow.z)));
    const int reach = max(2, int(flow.z) / 4 + 1);
    float finest = -1.0;
    int2 fine = int2(0, 0);
    [loop] for (int fy = -reach; fy <= reach; ++fy)
    {
        [loop] for (int fx = -reach; fx <= reach; ++fx)
        {
            const float cost = FineCost(origin, around + int2(fx, fy));
            if (cost >= 0.0 && (finest < 0.0 || cost < finest))
            {
                finest = cost;
                fine = int2(fx, fy);
            }
        }
    }
    if (finest < 0.0 || abs(fine.x) == reach || abs(fine.y) == reach)
        return;
    const int2 whole = around + fine;
    const float4 next = float4(FineCost(origin, whole + int2(-1, 0)), FineCost(origin, whole + int2(1, 0)),
        FineCost(origin, whole + int2(0, -1)), FineCost(origin, whole + int2(0, 1)));
    if (min(min(next.x, next.y), min(next.z, next.w)) < 0.0)
        return;
    const float2 motion = float2(whole) + float2(Between(next.x, finest, next.y), Between(next.z, finest, next.w));
    fillState.Store(word, asuint(motion.x));
    fillState.Store(word + 4u, asuint(motion.y));
    fillState.Store(word + 8u, 1u);
}

// ---- the fill's passes. Each round FitCS writes, per group of 8 x 8 grid points, what the points it keeps put into
// the fit's normal equations, and SolveCS adds the groups up and solves them into model `iteration`.
groupshared float fitSums[64][FIT_WORDS];

[numthreads(8, 8, 1)]
void FitCS(uint3 id : SV_DispatchThreadID, uint3 tile : SV_GroupID, uint index : SV_GroupIndex)
{
    // The frame's counts start at zero; the decision of the frame before (FILL_WAS_ON) stays for DecideCS.
    if (iteration == 0u && index == 0u && tile.x == 0u && tile.y == 0u)
    {
        [unroll] for (uint word = 0u; word < 7u; ++word)
            fillState.Store((COUNTS_WORD + word) * 4u, 0u);
        fillState.Store(FILL_HELD, 0u);
        fillState.Store(FILL_CARRIED, 0u);
        fillState.Store(FILL_OFF, 0u);
        fillState.Store(FILL_REPLACED, 0u);
        fillState.Store(FILL_BACKED, 0u);
        fillState.Store(FILL_GAME, 0u);
        fillState.Store(FILL_PICTURE, fill.x == 2u ? 1u : 0u);
    }
    [unroll] for (uint clear = 0u; clear < uint(FIT_WORDS); ++clear)
        fitSums[index][clear] = 0.0;

    uint2 at = Matching(id.xy, uint2(FIT_COLUMNS, FIT_ROWS), sizes.xy);
    float2 ndc = Ndc(at);
    float2 motion = float2(0.0, 0.0);
    bool keep = false;
    // A place's tolerance is never finer than what its motion was measured to.
    float measured = 0.0;
    if (fill.x == 2u)
    {
        // The picture camera: every other grid point each way is one of FlowCS's places, at the middle of the block
        // of picture it followed; its motion is in luma texels.
        const uint2 place = id.xy >> 1u;
        const uint word = (FLOW_WORD + (place.y * FLOW_COLUMNS + place.x) * 3u) * 4u;
        const float2 uv = FlowCentre(place) / float2(sources.zw);
        const float2 toOutput = float2(sizes.xy) / float2(sources.zw);
        at = min(uint2(uv * float2(sizes.xy)), sizes.xy - 1u);
        ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
        motion = float2(asfloat(fillState.Load(word)), asfloat(fillState.Load(word + 4u))) * toOutput - fillTuning.zw;
        keep = (id.x & 1u) == 0u && (id.y & 1u) == 0u && fillState.Load(word + 8u) != 0u;
        measured = max(toOutput.x, toOutput.y);
    }
    else
    {
        const float2 stored = StoredAt(at);
        motion = (stored - decode.xy) * decode.zw;
        keep = !StoredEmpty(stored);
    }
    // One depth everywhere where the fit is not to read the scene's (blank.z): the camera's turn alone.
    float depth = 0.0;
    if (blank.z != 0.0)
        depth = SceneDepthAt(at);
    // A real vector over a real depth (a number fails every comparison).
    keep = keep && abs(motion.x) < float(sizes.x) && abs(motion.y) < float(sizes.y) && depth >= 0.0 && depth <= 1.0;
    float miss = 0.0, reach = 0.0;
    if (iteration == 1u)
    {
        // The far points: no nearer than FAR_SHARE times the mean nearness of every point with a vector (round 0).
        keep = keep && NearnessOf(depth) <= FAR_SHARE * asfloat(fillState.Load(15u * 4u));
    }
    else if (iteration != 0u)
    {
        // Round 2 against the far points' fit, or the first fit when that does not hold; round 3 against round 2's.
        const uint base = iteration == 2u && !ModelHolds(1u) ? 0u : iteration - 1u;
        float2 predicted = float2(0.0, 0.0);
        const bool placed = ModelHolds(base) && Predict(base, ndc, depth, predicted);
        miss = distance(motion, predicted);
        reach = length(predicted);
        const float tolerance = iteration == 2u ? max(max(4.0 * fillTuning.x, 0.25 * reach), 2.0 * measured)
            : max(max(1.5 * fillTuning.x, 0.08 * reach), measured);
        keep = keep && placed && miss < tolerance;
    }
    if (keep)
    {
        // Where the point was a frame ago, in NDC.
        const float2 previous = ndc + float2(motion.x, -motion.y) * 2.0 / float2(sizes.xy);
        const float rowX[11] = {ndc.x, ndc.y, depth, 1.0, 0.0, 0.0, 0.0, 0.0, -previous.x * ndc.x, -previous.x * ndc.y,
            -previous.x * depth};
        const float rowY[11] = {0.0, 0.0, 0.0, 0.0, ndc.x, ndc.y, depth, 1.0, -previous.y * ndc.x, -previous.y * ndc.y,
            -previous.y * depth};
        uint k = 0u;
        [unroll] for (uint i = 0u; i < 11u; ++i)
        {
            [unroll] for (uint j = i; j < 11u; ++j)
            {
                fitSums[index][k] = rowX[i] * rowX[j] + rowY[i] * rowY[j];
                ++k;
            }
        }
        // The right side is the move itself, not where the point was: the solve finds the matrix's change from a
        // camera that did not move (SolveCS), a small number solved to float precision of its own size.
        const float2 shift = previous - ndc;
        [unroll] for (uint r = 0u; r < 11u; ++r)
            fitSums[index][66u + r] = rowX[r] * shift.x + rowY[r] * shift.y;
        fitSums[index][77u] = 1.0;
        fitSums[index][78u] = miss * miss;
        fitSums[index][79u] = reach;
        fitSums[index][80u] = NearnessOf(depth);
        if (iteration == FIT_ROUNDS - 1u)
        {
            uint was;
            fillState.InterlockedMax(FILL_NEAREST, asuint(max(NearnessOf(depth), 0.0)), was);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint word = index; word < uint(FIT_WORDS); word += 64u)
    {
        float total = 0.0;
        [loop] for (uint row = 0u; row < 64u; ++row)
            total += fitSums[row][word];
        fillState.Store((PARTIALS_WORD + (tile.y * FIT_GROUPS_X + tile.x) * uint(FIT_WORDS) + word) * 4u, asuint(total));
    }
}

// ---- SolveCS, JudgeCS and DecideCS
groupshared float solveTotals[FIT_WORDS];

[numthreads(64, 1, 1)]
void SolveCS(uint index : SV_GroupIndex)
{
    for (uint word = index; word < uint(FIT_WORDS); word += 64u)
    {
        float total = 0.0;
        [loop] for (uint tile = 0u; tile < FIT_GROUPS; ++tile)
            total += asfloat(fillState.Load((PARTIALS_WORD + tile * uint(FIT_WORDS) + word) * 4u));
        solveTotals[word] = total;
    }
    GroupMemoryBarrierWithGroupSync();
    if (index != 0u)
        return;
    float a[11][11];
    float b[11];
    uint k = 0u;
    [unroll] for (uint i = 0u; i < 11u; ++i)
    {
        [unroll] for (uint j = i; j < 11u; ++j)
        {
            a[i][j] = solveTotals[k];
            a[j][i] = solveTotals[k];
            ++k;
        }
    }
    [unroll] for (uint r = 0u; r < 11u; ++r)
        b[r] = solveTotals[66u + r];
    const float count = solveTotals[77];
    const float points = max(count, 1.0);
    // Enough points, spread over the screen: a few in one corner (a fish) do not tell the camera's motion.
    const float meanX = a[0][3] / points, meanY = a[1][3] / points;
    bool holds = count >= FIT_MIN_POINTS && a[0][0] / points - meanX * meanX >= FIT_MIN_SPREAD
        && a[1][1] / points - meanY * meanY >= FIT_MIN_SPREAD;
    // The unknowns are the matrix's change from a camera that did not move (m00 = m11 = 1, the rest 0): with x' - x on
    // the right side, x' (m30 x + m31 y + m32 d + 1) = m00 x + ... becomes x' - x = (m00 - 1) x + m01 y + ... - x' (m30 x
    // + m31 y + m32 d), the same normal matrix. Every unknown on one footing (the depth's columns are small beside the
    // others), and pulled a little towards no change along what the points cannot tell apart, one depth everywhere
    // above all.
    float scale[11];
    [unroll] for (uint s = 0u; s < 11u; ++s)
        scale[s] = rsqrt(max(a[s][s], 1e-30));
    [unroll] for (uint i2 = 0u; i2 < 11u; ++i2)
    {
        [unroll] for (uint j2 = 0u; j2 < 11u; ++j2)
            a[i2][j2] *= scale[i2] * scale[j2];
        a[i2][i2] += FIT_RIDGE;
        b[i2] *= scale[i2];
    }
    // Cholesky, the lower triangle in place. Every loop is unrolled: FXC cannot index a local array by a loop
    // counter it keeps as a loop here (X3504/X3696), and 11 unknowns make a small program unrolled.
    [unroll] for (uint c = 0u; c < 11u; ++c)
    {
        float pivot = a[c][c];
        [unroll] for (uint p = 0u; p < c; ++p)
            pivot -= a[c][p] * a[c][p];
        if (!(pivot > 1e-9))
        {
            holds = false;
            pivot = 1.0;
        }
        const float diagonal = sqrt(pivot);
        a[c][c] = diagonal;
        [unroll] for (uint below = c + 1u; below < 11u; ++below)
        {
            float value = a[below][c];
            [unroll] for (uint p2 = 0u; p2 < c; ++p2)
                value -= a[below][p2] * a[c][p2];
            a[below][c] = value / diagonal;
        }
    }
    float z[11], t[11];
    [unroll] for (uint zero = 0u; zero < 11u; ++zero)
    {
        z[zero] = 0.0;
        t[zero] = 0.0;
    }
    [unroll] for (uint f = 0u; f < 11u; ++f)
    {
        float value = b[f];
        [unroll] for (uint p3 = 0u; p3 < f; ++p3)
            value -= a[f][p3] * z[p3];
        z[f] = value / a[f][f];
    }
    [unroll] for (int g = 10; g >= 0; --g)
    {
        float value = z[g];
        [unroll] for (int p4 = g + 1; p4 < 11; ++p4)
            value -= a[p4][g] * t[p4];
        t[g] = value / a[g][g];
    }
    const uint model = iteration * MODEL_WORDS * 4u;
    [unroll] for (uint m = 0u; m < 11u; ++m)
    {
        const float coefficient = t[m] * scale[m] + (m == 0u || m == 5u ? 1.0 : 0.0);
        holds = holds && abs(coefficient) < 1e6;   // a number fails
        fillState.Store(model + m * 4u, asuint(coefficient));
    }
    const float reach = solveTotals[79] / points;
    fillState.Store(model + 44u, holds ? 1u : 0u);
    fillState.Store(model + 48u, asuint(count));
    fillState.Store(model + 52u, asuint(sqrt(solveTotals[78] / points)));
    fillState.Store(model + 56u, asuint(reach));
    fillState.Store(model + 60u, asuint(solveTotals[80] / points));   // the points' mean nearness (round 0's: FitCS)
    if (iteration != FIT_ROUNDS - 1u)
        return;
    // A frame whose fit does not hold takes the last fit that did, for up to HOLD_FRAMES frames in a row: one frame of
    // zero vectors makes a generator take the picture as standing still until its history clears, a smear for a
    // second or two (alpha.12 in Subnautica, 14 Nov). Only straight after a frame that ran the fill too (fill.z): the
    // last fit says nothing about a camera after a pause.
    if (holds)
    {
        [unroll] for (uint copy = 0u; copy < 11u; ++copy)
            fillState.Store((LAST_WORD + copy) * 4u, fillState.Load(model + copy * 4u));
        fillState.Store(LAST_REACH, asuint(reach));
        fillState.Store(LAST_VALID, 1u);
        fillState.Store(LAST_AGE, 0u);
        fillState.Store(LAST_NEAREST, fillState.Load(FILL_NEAREST));
        return;
    }
    const uint age = fillState.Load(LAST_AGE);
    if (fill.z == 0u || fillState.Load(LAST_VALID) == 0u || age >= HOLD_FRAMES)
    {
        fillState.Store(LAST_VALID, 0u);
        return;
    }
    [unroll] for (uint take = 0u; take < 11u; ++take)
        fillState.Store(model + take * 4u, fillState.Load((LAST_WORD + take) * 4u));
    fillState.Store(model + 44u, 1u);
    fillState.Store(model + 56u, fillState.Load(LAST_REACH));
    fillState.Store(FILL_NEAREST, fillState.Load(LAST_NEAREST));
    fillState.Store(FILL_HELD, 1u);
    fillState.Store(LAST_AGE, age + 1u);
}

// The last fit against the picture: at a grid of luma texels where the fill would write, |now - before| ("still")
// and |now - before where the fitted motion says the point was| ("moved"), in 8-bit luma steps.
[numthreads(8, 8, 1)]
void JudgeCS(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= JUDGE_COLUMNS || id.y >= JUDGE_ROWS || !ModelHolds(FIT_ROUNDS - 1u))
        return;
    const uint2 texel = Matching(id.xy, uint2(JUDGE_COLUMNS, JUDGE_ROWS), sources.zw);
    const uint2 at = Matching(texel, sources.zw, sizes.xy);
    // The picture camera writes everywhere: there is no vector of the game's to stand aside for.
    if (fill.x != 2u && !StoredEmpty(StoredAt(at)))
        return;
    float depth = blank.x;
    if (modes.x != 0u)
        depth = SceneDepthAt(at);
    if (!(NearnessOf(depth) <= asfloat(fillState.Load(FILL_NEAREST))))
        return;
    float2 motion;
    if (!Predict(FIT_ROUNDS - 1u, Ndc(at), depth, motion))
        return;
    const float2 lumaSize = float2(sources.zw);
    const float2 source = float2(texel) + 0.5 + motion * lumaSize / float2(sizes.xy) + JitterStep();
    if (source.x < 0.0 || source.y < 0.0 || source.x > lumaSize.x || source.y > lumaSize.y)
        return;
    const float now = lumaNow.Load(int3(texel, 0)) * 255.0;
    const uint still = uint(abs(now - LumaBeforeAt(int2(texel), JitterStep()) * 255.0) + 0.5);
    const uint moved = uint(abs(now - lumaBefore.SampleLevel(linearClamp, source / lumaSize, 0.0) * 255.0) + 0.5);
    uint was;
    fillState.InterlockedAdd(FILL_POINTS, 1u, was);
    fillState.InterlockedAdd(FILL_STILL, still, was);
    fillState.InterlockedAdd(FILL_MOVED, moved, was);
}

// The fill is used when the fit holds (or a held one stands in), unless the picture vetoes it: the picture says the
// fitted motion is clearly worse than "nothing moved" where it would fill. The veto is for a small fitted motion (a
// camera standing still beside swaying plants fits a small motion the picture does not show) and for a held fit (the
// camera may have stopped since); a large fresh fit stands, so that hands passing through the picture do not switch
// it off (alpha.12 in Subnautica, 14 Nov: 5 to 21 % of fitted frames vetoed, each a frame of zero vectors). Where the
// veto applies it needs the picture's agreement: lights that move with the camera, fog, particles and grain leave a
// moving camera's picture far from a clean match (Subnautica's census frames: moved/still 0.7 to 1.1 with the camera
// moving), hence the margins. Easier to stay on than to come on, so a frame on the edge does not switch it back and
// forth.
// A held fit, and a small one that is off, need the picture's agreement on this frame; a small one that is on stays
// on until the picture has disagreed VETO_FRAMES frames in a row.
[numthreads(1, 1, 1)]
void DecideCS()
{
    // The game's own camera (GameCameraCS) is used whatever the picture says; JudgeCS still measures it, for the report.
    if (fillState.Load(FILL_GAME) != 0u)
    {
        fillState.Store(VETO_RUN, 0u);
        fillState.Store(FADE_STEP, 0u);
        fillState.Store(FILL_FADE, asuint(1.0));
        fillState.Store(FILL_ON, 1u);
        fillState.Store(FILL_WAS_ON, 1u);
        return;
    }
    const uint points = fillState.Load(FILL_POINTS), still = fillState.Load(FILL_STILL), moved = fillState.Load(FILL_MOVED);
    const bool was = fill.z != 0u && fillState.Load(FILL_WAS_ON) != 0u;
    const bool held = fillState.Load(FILL_HELD) != 0u;
    const float reach = asfloat(fillState.Load(((FIT_ROUNDS - 1u) * MODEL_WORDS + 14u) * 4u));
    const bool vetoable = held || !(reach >= VETO_REACH * fillTuning.x);
    const bool evidence = fill.y != 0u && points >= JUDGE_MIN_POINTS;
    const bool agrees = evidence && float(moved) < (was ? 1.25 : 1.1) * float(still);
    const uint before = fill.z != 0u ? fillState.Load(VETO_RUN) : 0u;
    const uint run = evidence ? (agrees ? 0u : min(before + 1u, 1000u)) : before;
    fillState.Store(VETO_RUN, run);
    bool on = ModelHolds(FIT_ROUNDS - 1u);
    if (vetoable)
        on = on && (held || !was ? agrees : run < VETO_FRAMES);
    // A fill that was on, vetoed now, fades out with this frame's fit over FADE_FRAMES frames.
    float fade = 1.0;
    uint fading = 0u;
    if (!on && was && ModelHolds(FIT_ROUNDS - 1u))
    {
        fading = fillState.Load(FADE_STEP) + 1u;
        if (fading < FADE_FRAMES)
        {
            on = true;
            fade = 1.0 - float(fading) / float(FADE_FRAMES);
        }
    }
    fillState.Store(FADE_STEP, fading);
    fillState.Store(FILL_FADE, asuint(fade));
    fillState.Store(FILL_ON, on ? 1u : 0u);
    fillState.Store(FILL_WAS_ON, on ? 1u : 0u);
}
// ---- the game's own camera (ue4view.1, Inputs::gameCamera)
// Its ClipToPrevClip, read from its constants this frame (Unreal Engine's view buffer), stands in for the fit: no
// FitCS or SolveCS runs, and model FIT_ROUNDS - 1 holds the game's matrix. It fills every place the game left without
// a vector, however near: an engine that hands over its camera writes vectors for whatever moves of itself or with the
// camera (Unreal does), so what it left at exactly zero is the world, standing still, which the camera's motion moves
// exactly. The frame's counts start at zero as FitCS's first round starts them; the other rounds' models hold nothing.
// It also becomes the last fit that held, so a frame without the game's camera right after it may hold it as it
// holds a fit. DecideCS takes it whatever the picture says.
#define GAME_NEAREST 2.0
[numthreads(1, 1, 1)]
void GameCameraCS()
{
    [unroll] for (uint word = 0u; word < 7u; ++word)
        fillState.Store((COUNTS_WORD + word) * 4u, 0u);
    fillState.Store(FILL_HELD, 0u);
    fillState.Store(FILL_CARRIED, 0u);
    fillState.Store(FILL_OFF, 0u);
    fillState.Store(FILL_REPLACED, 0u);
    fillState.Store(FILL_BACKED, 0u);
    fillState.Store(FILL_GAME, 1u);
    fillState.Store(FILL_PICTURE, fill.x == 2u ? 1u : 0u);
    // Every surface: a nearness above any the depth gives (NearnessOf runs from 0 to 1).
    fillState.Store(FILL_NEAREST, asuint(GAME_NEAREST));
    [unroll] for (uint fit = 0u; fit < FIT_ROUNDS; ++fit)
    {
        const uint model = fit * MODEL_WORDS * 4u;
        [unroll] for (uint k = 0u; k < 11u; ++k)
            fillState.Store(model + k * 4u, asuint(gameCamera[k / 4u][k % 4u]));
        fillState.Store(model + 44u, fit == FIT_ROUNDS - 1u ? 1u : 0u);
        [unroll] for (uint rest = 12u; rest < 16u; ++rest)
            fillState.Store(model + rest * 4u, 0u);
    }
    [unroll] for (uint copy = 0u; copy < 11u; ++copy)
        fillState.Store((LAST_WORD + copy) * 4u, asuint(gameCamera[copy / 4u][copy % 4u]));
    fillState.Store(LAST_REACH, 0u);
    fillState.Store(LAST_VALID, 1u);
    fillState.Store(LAST_AGE, 0u);
    fillState.Store(LAST_NEAREST, asuint(GAME_NEAREST));
}
