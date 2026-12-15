# Frame Warp: next steps (plan, 2026-12-15)

Status of the 1.13.0 Frame Warp after the tests in Cyberpunk 2077, RESIDENT EVIL requiem and Crimson Desert, and
what to do next, in order. Nothing here is released yet.

## Where it stands

Fixed on 2026-12-14, built, installed only in Crimson Desert so far:

- **Presentation order.** Frame generation can evaluate the next real frame's first generated frame before it
  presents the real frame before it. The real frame took that evaluation from the queue and was labelled
  "generated 1", so the whole batch was turned from the wrong camera. Now, while the real frame is due, a present does
  not take from the queue (`addon_framewarp.inl`, OnPresent, `real_due`).
  - Crimson Desert: steps back in time went from 825 of 7586 warped presents (10.9 %) to 0 of 9482.
  - RESIDENT EVIL requiem (trace of 2026-12-14 18:11, old build): the same pattern 240 times ("real after generated
    1 of 5"), 227 steps back of 23468 (0.97 %). Not yet tested with the fix.
- **Camera positions.** The game's `cameraPos` is used when the game's own `clipToPrevClip` agrees with it at near
  points (fifty near planes ahead): `math::PositionCheck`, logged as "the game's camera positions are used now".
  The mouse part of the turn circles the point the camera orbits, estimated from the game's cameras (`g_orbit`,
  "circling" in the log; about 6 units in Crimson Desert, near 0 in first person).
  - Crimson Desert: accepted (near points 0.0 px off with positions, 5.0 px without). The player stays in place on
    warped frames.

Built on 2026-12-15 (after RESIDENT EVIL requiem in third person: edge strips up to 100 px and a halo around the
player), not yet tested in a game:

- **A.** Third person (the point circled more than five near planes ahead): lead `ThirdPersonLeadMs`, 8 ms.
- **B** (dropped). A generated frame turned no further than the real frame it leads up to: the last generated frames
  of each batch then stood still and turned less and less, and the real frame jumped on (9.7, 8.8, 6.6, 4.4, 2.2,
  then 10 degrees), a sawtooth every batch that made the weapon multiply when aiming. Taken out the same day.
- **C** (step 5 below). The edge fill also takes the real frame before, and runs on real frames too (log: "from the
  one before").
- **D.** Holes behind near things (where the depth the pixel shows swings between near and far) are filled from the
  real frame before or after where its depth shows that spot (`Holes`, log: "holes behind near things filled on").

Tested in RESIDENT EVIL requiem (2026-12-15 13:40, without B): the weapon no longer multiplies; left were dots
along the edges of near things and a thin copy of the hand's outline, the halo around the player in third person, wide
edge strips in quick third-person turns, and third person found for moments while aiming in first person. Built the
same day, not yet tested:

- **D2.** The hole test takes the nearest depth of the 3x3 around each pixel (no more single dots).
- **D3.** A hole no frame shows is filled with the background next to it, stretched (the halo).
- **A2.** Third person and first person each need 30 game frames in a row to switch.
- **A3.** In third person the mouse turns at most 0.5 degree past the game's newest camera (the edge strips).

Tested 2026-12-15 13:58: the same problems. The trace says why A3 and the lead could not help: the mouse turned
0.0 ms (median), the lead was 6.9 ms, all of it the game's own newer camera. What is seen is the warp to that camera.
Next: `Debug=1` now tints what the edges' and holes' pass writes, to tell its fills from NVIDIA's runtime's. Ideas
if the halo is the runtime's: RE Engine hair may not write depth (its edge then moves with the background);
`ThirdPersonLeadMs=0` (no warp in third person) as the fallback; `ViewModel=1` for the hand's outline in first person.

`Debug=1` video (2026-12-15 14:05): in first person the holes' pass filled a stretched copy of the arm beside the
held hand (yellow): the held hand opens no hole, the pass did not know it was held. Fixed: no hole in front of
HoldNearCm. In third person the halo is the holes the pass fills (blue from the newer frame, yellow stretched, about
50 px at a 1 to 1.5 degree warp), real holes: the player stays on screen while the background turns, so the width
is the warp itself.

Frame generation off and on (video 2026-12-15 14:24): off, the warp was 0.4 to 1 degree and NVIDIA's runtime
filled the holes (ours never ran) and it looked clean; on, 1.4 to 2.8 degrees, frames shown 30 ms after their
camera, holes over 200 px in third person, and the stretch (D3) and the 3x3 (D2) painted the stair's rails. D2 and
D3 taken out. Added: `GeneratedMouseOnly` (generated frames turned by the mouse alone from their own camera) and
the latency before and after the warp on the performance overlay.

Open problems:

1. **Crimson Desert: every other frame on screen is not warped.** The trace says all presents of a turn were warped;
   the recording (2026-12-14 18:29) alternates clean and warped frames (scene moves +110 px, +10 px, +100 px, ...),
   a 30 fps look. Cause unknown. The RenoDX add-on does not replace the swap chain, per the log.
2. **Crimson Desert: the HUD moves with the warp and the edges are stretched.** The game tags no picture without the
   HUD and no UI layer (`DLSSG.HUDLess=none`), so the HUD cannot be kept and the edge fill (which uses that picture)
   never runs. At about 33 real fps the warps are 3 to 6 degrees on average (up to 10), and the edge strip about
   220 px at 2560 wide. chasmlol's HUD method would fail here too: it also needs the picture without the HUD.
3. **RESIDENT EVIL requiem: the weapon multiplies when aiming.** `HoldNearCm` is not set (0, off; the log says
   "held near 0.0%"), so the weapon, fixed to the camera, is turned with the scene and comes back on the next real
   frame. Aiming makes it large and central. chasmlol 0.5.2 excludes everything nearer than 0.75 m in first person
   by default for this.
4. **Tears in RESIDENT EVIL requiem and Cyberpunk 2077.** Part of it is likely the presentation order fixed above,
   which these two games do not have yet. The last Cyberpunk trace (2026-12-14 18:05) never warped (learning the
   whole session), so it says nothing.

## Steps

### 1. Install the order and position fix in RESIDENT EVIL requiem and Cyberpunk 2077

Copy `build/native/xemfg/Release/renodx-mfgunlock-native.addon64` as `renodx-mfgunlock.addon64`, with a backup.

Check: `tools/framewarp_trace_check.py` shows steps back near 0 %; no "real after generated 1" pattern; the log says
whether the positions are used (first person: they should agree when walking).

### 2. Hold what is near the camera, by default in first person

- Test first: `[FrameWarp] HoldNearCm=75` in RESIDENT EVIL requiem; record aiming while turning.
- Then in code: when `HoldNearCm` is not set, hold what is nearer than 75 cm while the estimated orbit
  (`g_orbit`) is near 0 (first person); off in third person. Log the choice.
- If copies remain on generated frames: the hold mask comes from the real frame's depth, and the weapon on a
  generated frame is interpolated elsewhere; next try a mask from the depth of both real frames around it (both
  are known: `depth_before` and `depth`), widened by the weapon's motion between them.

Check: recording while aiming and turning shows one weapon; "held near" in the log above 0 %.

### 3. Find why Crimson Desert shows unwarped frames

- Record a turn with `[FrameWarp] Debug=1` (tints what was warped) and one with `Enabled=0` (the game's own pacing,
  same movement).
- Compare which presents of a batch are tinted on screen against the trace's `count`/`index`.

Check: every frame of a steady turn on screen is tinted; the video check shows even shifts, not +110/+10.

### 4. Smaller warps where the game gives no picture without the HUD

chasmlol's "Input delay": turn to a slightly older moment, so the warp and its edge strip are smaller, at the cost
of some of the latency gained. Here: a per-game default for `MaxLeadMs` (and `MaxDegrees`), lower when no picture
without the HUD is tagged (Crimson Desert: try `MaxLeadMs=10`, `MaxDegrees=3`). Optionally chasmlol's edge blur,
which hides the strip without the picture without the HUD.

Check: edge strip and HUD drag visibly smaller in Crimson Desert; the turn still earlier than without Frame Warp.

### 5. Fill the edges from the frame before too

Today the edge fill (`[FrameWarp] Edges`, `in.newer` in `addon_framewarp.inl`) runs only on generated frames, and
only from the real frame they lead up to: its picture without the HUD, turned with its own camera. That covers the
side the turn goes to. It does not cover a warp that overshoots: a turn that stops or reverses, where the strip opens
on the side the camera came from, nor real frames, which get no fill at all.

- Keep the previous real frame's picture without the HUD and its depth (the copies already hold three frames;
  `CopyFor(kHudless, id - 1)`), with its camera.
- Fill each made-up pixel from whichever of the two holds it: the next real frame for the side turned to, the one
  before for the side turned from. On a real frame, the one before only.
- Mark the pixels to fill the same way as now (where the warp had nothing to show); count fills by source in the
  log ("edges from the next real frame", and a new "from the one before").
- This is in line with NVIDIA's own description of Frame Warp filling gaps from earlier frames' colour and depth
  (to confirm in NVIDIA's documentation before building).
- Needs the game's picture without the HUD, like the fill today: not in Crimson Desert.

Check: in Cyberpunk 2077 or RESIDENT EVIL requiem, a quick turn that stops or reverses shows no stretched strip on
the side it came from; the new log count above 0; no HUD copied into the fill.

### 6. Draw the camera ahead (chasmlol's "Draw ahead"), Cyberpunk 2077 first

Before the game draws a frame, turn the camera it draws with to where the mouse will point when the warp runs, so
the warp has less left to make up (chasmlol's replay: about 33 % of the turn left, against 100 %).

- Per-game profile: the game's camera function, found by its bytes (chasmlol's `hook_frame_camera` and
  `src/camera_profiles.h` for Cyberpunk, MIT, credited). Other games need their own.
- Prediction: the mouse reports the game had not read yet, plus the mouse's speed over the last 5 ms carried to the
  warp, times about 0.7.
- The rest of the pipeline stays: the game hands Streamline the camera drawn ahead, and the warp makes up the rest.
- The weapon: its camera gets the game's own turn back (also game code), or it is drawn pushed aside.
- Risks: game code by bytes breaks with updates; single-player only, never with anti-cheat.

Check: in the trace, the warp's turn per frame drops by about half in a steady turn; the weapon steady.

## Not to do

- Do not reuse the old GPL-tainted 1.13.0 stash; chasmlol's code is MIT and is used with credit.
- No `ctest -C Release` until a release is called after manual tests.
- No guard band (the game drawn at a wider field of view and the warp zooming in, suggested 2026-12-15): dropped.
  The player keeps games at their widest field of view, so it would cost degrees of view or a per-game unlock past
  the menu's maximum, and it crops the HUD where the game gives no HUD layer.

2026-12-15, later: `ThirdPersonHold` (the player held in third person) worked in RESIDENT EVIL requiem. The
settings tuned there are the defaults now: `GeneratedMouseOnly=1`, `HoldNearCm=75`, `HoldGrowPx=28`,
`ThirdPersonHold=1`, `MaxDegrees=10`, `MaxLeadMs=20`. Frame Warp itself stays off by default.
