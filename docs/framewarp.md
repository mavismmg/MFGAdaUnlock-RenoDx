# Frame Warp (1.13.0)

> **WIP.** In quick turns the picture can smear at its edges and around the weapon, and not every game
> works. Tested in Cyberpunk 2077 and Resident Evil Requiem. It is off by default.

Frame Warp turns each frame just before it reaches the display. It turns the frame to where your mouse has moved
the camera since the game drew it, so the camera responds as fast as the display refreshes, even with frame
generation. The warp is done by NVIDIA's Reflex 2 Frame Warp runtime (`nvngx_latewarp.dll`). MFG Unlock does not
ship that file.

## What it needs

- A Direct3D 12 game that uses Streamline (DLSS) and gives it the camera (`slSetConstants`). Most DLSS games do.
- An NVIDIA GPU and NVIDIA's own `nvngx_latewarp.dll`, signed by NVIDIA. MFG Unlock looks in these places, in order:
  1. `[FrameWarp] RuntimePath`;
  2. beside the add-on;
  3. beside the game's exe;
  4. THE FINALS in any Steam library (it ships the file).
- A mouse the game reads as raw input.

## How it works with no per-game code

It learns everything from the game itself:

1. **The camera.** Each frame's camera axes and projection come from `slSetConstants`.
2. **World up.** It learns which way is up from how the camera's right axis moves as you look around.
3. **The camera check.** The cameras it builds are compared with the game's own `clipToPrevClip`. The warp starts
   only once they agree.
4. **The mouse.** It learns how many degrees one mouse count turns the camera, and whether the game shows a frame's
   input in that frame or one frame later, by comparing your mouse with the camera. This calibration follows chasmlol's
   reflex2-framewarp-reshade (MIT).
5. **Frame generation.** With NVIDIA frame generation or XeMFG DLSS-G on, each generated frame is recognised from
   DLSS-G's own frame index. That frame is warped from the in-between camera it actually shows.
6. **Where to turn to.** Each frame is turned to the moment it is shown, at most `MaxLeadMs` past its own camera.
   Where the game has already drawn a newer frame, its camera is used for that span and the mouse only for the rest.
   The moment each frame of a batch is shown is foretold from the real frames' own steady pace, so a slow pan never
   steps back.
7. **Where the camera stands.** The game's camera positions are used once they agree with its own `clipToPrevClip`
   at near points. A camera that circles the player (third person) then moves as it turns, and the player stays in
   place. In third person the lead is `ThirdPersonLeadMs` (8 ms) rather than `MaxLeadMs`, and the mouse turns at most
   half a degree past the game's newest camera: smaller turns, smaller edges and holes. Third person is decided only
   once the circling has held for 30 frames, so a moment of aiming in first person does not change the lead.

The panel shows how far the learning has come. Look around in game for a few seconds.

## HUD

If the game gives Streamline both its picture without the HUD and its HUD layer (colour and alpha), only the scene
turns and the HUD stays still. Generated frames keep the HUD still with the last real frame's HUD layer (with
XeMFG, from each generated frame's own picture without the HUD). Otherwise the whole picture turns, HUD included. The HUD's edge is softened and held over a few frames, so it does not
flicker.

## Edges

A turn reveals a strip at the picture's edge that the frame never drew. The runtime fills it with the unturned
frame, which shows as a seam. The strip is filled from the next real frame (on a generated frame), which already
looks that way, or from the real frame before, which covers a turn that stops or comes back; otherwise from the
frame's own nearest edge.

When the camera moves (walking, or circling the player in third person), what is near uncovers a little of what is
behind it. The runtime fills those holes from the pixels around them, a halo. Where the real frame before or after
shows that spot (its depth says so), the hole is filled from it instead (`Holes`, on by default). A near thing held
in place (`HoldNearCm`, 75 cm by default) opens no hole. In third person `ThirdPersonHold` (on by default) holds
the player the same way: what is about as near as the point the camera circles. What the game draws beside them
without depth, such as a sight's glow or the tips of the hair, is not found near by depth; `HoldGrowPx` (2 px by
default) is a margin around what is held that takes it in, so it does not turn with the scene and come apart.
`HoldMoving` (on by default) also holds, in third person, what the game's motion vectors say moves with the camera: where the
camera's own motion (its `clipToPrevClip`, from the depth) moves the scene, the pixel stays. That finds what has
no depth but has motion, while the camera turns. In third person what was found is remembered where it was on screen and fades to
half in 0.15 s: there the camera circles a point near the player, where little moves
either way, so each turn finds part of her and the parts add up. It also looks at the picture without the HUD, near
what is held: what keeps its colour on screen while the scene behind it, moved by the camera, would have brought
another stays too. That finds a sight's glow, which has neither depth nor motion vectors.

`Background` (off by default: in Cyberpunk 2077 it still painted over parts of the weapon) keeps the scene behind what is held. Each new frame stores its picture without the HUD and
its depth where nothing is held, and where something is, what was kept a frame before, followed with the camera. A turn
brings out scene beside the held weapon or player that the frame drawn does not have. There it is shown from what was
kept, seen while the camera turned, instead of the smear NVIDIA's runtime makes up. `Debug` shows it yellow.

With frame generation each frame is shown some 30 ms after its camera, and turning it to the game's newer cameras
makes a larger warp, with wider holes. `GeneratedMouseOnly` (on by default) turns the generated frames from their own
camera by the mouse alone: the same moment, so the same latency taken back in a turn, but a turn only, without the
game's own moves (walking, recoil), which opens no holes behind near things.

The defaults are those tuned in RESIDENT EVIL requiem (2026-12-15).

The performance overlay (detail 1 and up) shows Frame Warp's latency: from the mouse read for a frame's camera to the
frame shown, as drawn and as warped, over the frames it turned (a frame left still says the same either way); a
frame held to `MaxDegrees` counts the part of the way it turned. `MaxLeadMs` (the panel) is the most it takes back.

Both need the game's picture without the HUD.

## Limits of the runtime

- It turns at most about half the picture's width (45 degrees at 16:9). Past that it shows the frame unturned.
- It keeps no history: each frame is warped on its own.
- After six failed warps in 32 frames the warp pauses for a second, so warped and unwarped frames do not alternate.

## Limits

- It does not run on Vulkan or D3D11, and it does not run for games that don't use Streamline.
- NVIDIA's own DLSS-G backend is untested with Frame Warp: every test used XeMFG DLSS-G (XMX).
- It warps rotation only. Walking, strafing, recoil and the game's own camera moves are not predicted.
- It predicts the mouse only (raw input). A controller's turns are not predicted.
- Quick turns show scene the game never drew: a seam or stretched strip at the edges, a smear or halo around the
  weapon and the third-person character. Smaller `MaxDegrees` and `MaxLeadMs` make them smaller.
- A sight's glow is found by colour, near the weapon only; over a plain background it can still come apart.
- Tested on an RTX 4070 SUPER only, in Cyberpunk 2077 and RESIDENT EVIL requiem.
- It changes every frame the game presents and loads a runtime the game did not ship: do not use it in online games
  with anti-cheat.
