# Settings and runtime versions

Part of the [MFG Unlock](../README.md) documentation. Sections: [Version Matrix and Advanced Runtime Setup](#version-matrix-and-advanced-runtime-setup), [Settings](#settings).

## Version Matrix and Advanced Runtime Setup

The table separates general fixed-MFG compatibility from features that depend
on the new Dynamic ABI. “Validated” means the listed path has been exercised;
it is not a universal claim for every game or presentation setup.

| DLSS-G | Streamline | General addon / fixed MFG | Automatic Guard | UI Composition | Dynamic MFG | VSync / G-SYNC notes |
|---|---|---|---|---|---|---|
| 310.9.0 | 2.12.x | Validated legacy/compatibility path | Validated | Not release-validated on this older wrapper | Not supported by this release | Keep the game's established sync path; do not assume the 2.14.1 Dynamic/VSync behavior |
| 310.9.0 | 2.14.0 / internal RC builds | Fixed MFG may work, including NVIDIA App override builds | Not release-validated as a complete combination | Not release-validated | The underlying runtime may expose Dynamic without VSync when its capability bit is true, but this addon does not advertise this combination as supported | Do not assume 2.14.1 VSync/frame-limiter behavior; use the exact current stack below for release testing |
| 310.9.1 | 2.14.1 | Previously validated path | Validated | Validated where the game supplies a correct pair; slight provider cost is expected | Supported on D3D12 when the runtime capability bit is true; final in-game release retest pending | VSync optional; with VSync, target follows refresh. G-SYNC remains a driver/display choice; capability and Independent Flip still matter |

| 310.9.16 | 2.14.16 | Played with XeMFG DLSS-G in several games (1.8.3–1.8.5) | In-game validation pending | In-game validation pending | Tested in Cyberpunk 2077 with XeMFG DLSS-G, including the NVIDIA app override copy and the Dynamic ceiling (1.8.5) | Same public Dynamic/VSync interface as 2.14.1; tested with driver VSync + G-SYNC |
| 310.9.1 or newer | 2.14 or newer | Fixed MFG follows the provider gate (exact or generic profile) | Not release-validated | Not release-validated | Accepted by the 1.8.5 version minimum on D3D12; the runtime's support bit decides | VSync with Dynamic needs 2.14.1 or newer |

### Manually using the current NVIDIA runtime

> [!IMPORTANT]
> **Do not assume that updating the NVIDIA App or display driver installs
> DLSS-G 310.9.16 and Streamline 2.14.16 into a game.** Games normally keep the
> DLLs they ship, while NVIDIA App driver-profile overrides may load a different
> module from an NVIDIA cache. For the supported Dynamic configuration, the
> files currently have to be installed manually and the driver overrides must
> be returned to application-controlled/default behavior.

Dynamic MFG in this release requires the game process to **actually load** both:

- `nvngx_dlssg.dll` **310.9.16**
- the complete matching Streamline **2.14.16** runtime, including at least the
  game's corresponding `sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`,
  Reflex/PCL components, and any other Streamline plugins that game requires

Replacing only `nvngx_dlssg.dll` is not sufficient. Likewise, seeing a 2.14.16
DLL in the game directory does not prove that the process selected it.

- Normal users can obtain the current game DLL from the established
  [TechPowerUp DLSS Frame Generation archive](https://www.techpowerup.com/download/nvidia-dlss-3-frame-generation-dll/).
- Developers and advanced users can obtain
  [Streamline 2.14.16 from NVIDIA](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.14.16),
  inspect NVIDIA's official
  [Windows DLSS library directory](https://github.com/NVIDIA/DLSS/tree/main/lib/Windows_x86_64/rel),
  and consult the
  [DLSS 310.9.16 release](https://github.com/NVIDIA/DLSS/releases/tag/v310.9.16).

#### Required installation and override checklist

1. Back up the original game DLLs.
2. Install `nvngx_dlssg.dll` 310.9.16 manually.
3. Install the **complete, version-matched** Streamline 2.14.16 set. Never mix
   `sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`, `sl.reflex.dll`, or
   other Streamline components from different packages.
4. Open the NVIDIA App, check both **Global Settings** and the game's own
   profile, and set **DLSS Override - Frame Generation** plus the Frame
   Generation entry under **DLSS Override - Model Presets** to **Use the 3D
   application setting**. Apply the changes.
5. If NVIDIA Profile Inspector (NVPI) has been used, open the same game profile
   and return every DLSS Frame Generation/NGX override changed there to its
   NVIDIA default or application-controlled value, then apply the profile.
   NVIDIA App and NVPI edit driver-profile state; leaving an override active in
   either place can make the manually installed DLL lose selection again.
6. In MFG Unlock choose **Streamline runtime selection -> Prefer local runtime
   - disable OTA**. If the panel says this policy did not reach `slInit`, enable
   **early addon loading for next restart**.
7. Exit the game completely and start it again. Do not rely on an in-game reload
   after changing DLLs, driver overrides, runtime selection, or early loading.
8. Verify the **loaded** versions and paths in the MFG Unlock panel and
   `ReShade.log` before enabling Dynamic MFG.

For example, a path containing
`ProgramData\\NVIDIA\\NGX\\models\\sl_dlss_g_override_0` means the driver/NVIDIA
App override is active. In that situation a 2.14.16 file beside the executable
can be completely ignored. Do not delete NVIDIA cache directories as a normal
installation step; correct the driver profile instead.

Success means the log reports all of the following from the same launch:

```text
observed Streamline DLSS-G wrapper version 2.14.16.0 from ...
verified mapped DLSS-G provider candidate version 310.9.16.0
slDLSSGGetState confirms NVIDIA Dynamic MFG support
NVIDIA Dynamic MFG accepted
```

If VSync is enabled, the last line can still report Dynamic as accepted, but
the numeric `DynamicTargetFPS` is intentionally ignored and the provider aims
near the active display refresh. Streamline 2.14.1 introduced supported VSync and
frame-limiter behavior to Dynamic mode; it does not make a custom Dynamic target
override the monitor-refresh target while VSync is active.

The addon does not write NVIDIA driver profiles, NVPI settings, or NVIDIA App
settings. Public
`NvAPI_NGX_GetNGXOverrideState` is used only by the optional diagnostic tool to
observe override feedback; there is no verified public NVAPI call here that can
safely force this per-game policy after Streamline/NGX initialization. To stop
Streamline itself from choosing downloaded OTA plugins during a controlled test,
select **Prefer local runtime**, restart, and verify the loaded paths/versions in
the log.

## Settings

Written to your `ReShade.ini` under `[RenoDX.MFGUnlock]`:

| Key | Default | Meaning |
|---|---|---|
| `Enabled` | `1` | Enables the addon for the next launch; changing this requires a restart so live memory patches cannot be left in a partial state |
| `MaxCount` | `4` | The `DLSSG.MultiFrameCountMax` value reported to the runtime |
| `ForceFlipMeteringOff` | `0` | Normally leave off. Enable only if 3x/4x freezes; this forces Streamline's legacy software pacing fallback and requires a game restart |
| `TemporalFix` | `1` | The interpolation correction. Leave on; changing it requires a restart |
| `BlackwellFrameworkKernels` | `1` | Uses the exact-fingerprint Blackwell motion-vector/inpaint/inpaint-decision replacements when the installed provider matches; otherwise falls back to the 0.7 temporal correction. Changing it requires a restart |
| `ExperimentalAdaptiveQuality` | `1` | Enables the coordinated geometry, warp-confidence, border and inpaint quality path; restart required |
| `AdaptiveQualityProfile` | `3` | `1` preserves Stable V1, `2` selects Flicker-Reduced V2, and `3` selects the default Luminance + Directional V3. Existing saved V1/V2 values are preserved; missing keys use V3 and invalid values fail closed to V1 |
| `AdaptiveQualityV3Photometric` | `1` | Developer A/B control for local-luminance-normalized luma/chroma confidence. Off retains V2 absolute-RGB confidence inside the V3 profile; restart required |
| `AdaptiveQualityV3DirectionalBorder` | `1` | Developer A/B control for motion-directional border tapering. Off retains V2's symmetric taper; restart required |
| `AdaptiveQualityV3OrientedGeometry` | `1` | Developer A/B control for motion-oriented cardinal/diagonal support. Off deliberately requests geometry V2; restart required |
| `AdaptiveQualityV3StabilityMode` | `1` effective | Local Stable in the official release and border-axis candidate. Saved temporal selections are ignored without rewriting them; research builds are separate. |
| `AdaptiveQualityV3InpaintMode` | `0` effective | V2 Compatibility in the official release and border-axis candidate. Saved V3/temporal selections are ignored without rewriting them. |
| `ThinGeometryIntermediateScatter` | `1` | Experimental recommended default: retains more motion information while constructing intermediate generated frames; keeps the separate depth test and requires the validated full Blackwell path. Disable per game if it adds ghosting or disocclusion artifacts |
| `ThinGeometryValidatedWarpBlend` | `1` | Experimental recommended default paired with Intermediate scatter retention: validates warped candidates before gradually increasing their blend weight; may reduce thin-detail flicker but can increase temporal persistence. Requires a restart |
| `ThinGeometryPreviousScatter` | `0` | Unstable advanced research control for a separate previous-to-current motion-rejection path; not recommended for normal use |
| `BoundaryArtifactMitigationMode` | `1` | `0` restores the 0.9 intermediate-retention behavior, `1` is **Balanced** (recommended default for fresh configurations), and `2` is Aggressive. Existing saved choices are preserved; changing it requires a restart |
| `ForceMultiplier` | `0` | `0` respects the game's own choice; `2`–`6` requests that exact multiplier, whether it is higher or lower than the game's choice |
| `DynamicMFG` | `0` | Requests native NVIDIA Dynamic MFG on D3D12 with DLSS-G 310.9.1 or newer and Streamline 2.14 or newer (1.8.5; before, exactly 310.9.1/310.9.16 + 2.14.1/2.14.16), after the runtime reports support; takes priority over `ForceMultiplier` while active |
| `DynamicTargetFPS` | `0` | Dynamic output target; `0` follows display refresh. With VSync active, Streamline ignores a nonzero value and follows refresh instead |
| `DynamicMaxMultiplier` | `0` | 1.8.5. The highest multiplier Dynamic MFG may pick: `0` keeps the driver's or NVIDIA app's value, `2`–`6` is "Up to 2x"–"Up to 6x". Given to Streamline in this game only; the driver profile is not changed. Since 2.0.0 a change in the panel applies at once, or after a restart when the Streamline plugin is not recognized |
| `ReflexSourceFpsCap` | `0` | Compatibility key for **Output FPS Cap (Reflex)**. Despite the historical key name, the number is the final/output FPS ceiling; `120` targets up to approximately 120 displayed FPS |
| `ReflexModeOverride` | `0` | `0` preserves the game setting; `1` uses FG-safe Off by keeping Streamline at Low Latency and bypassing only `slReflexSleep` (the NVIDIA overlay still shows Reflex On); `2` forces On; `3` forces On + Boost. With Frame Generation on, DLSS-G paces its own queue, so these usually measure the same latency; Boost helps only when the CPU is the bottleneck. A change in the panel applies on the game's next Reflex sleep |
| `ReflexPacingMethod` | `0` | `0` uses native `slReflexSleep`; `1` requests the experimental DXGI Waitable path after its 120-token safety probe |
| `ReflexVrrHeadroomEnabled` | `0` | Enables the final/output Reflex cap derived from verified VRR refresh and the configured headroom |
| `ReflexVrrHeadroomBasisPoints` | `100` | VRR headroom from `50` to `300` basis points (0.5%-3.0%); invalid values normalize to 1.0% |
| `DynamicReflexSourceCap` | `0` | Legacy migration flag. New configurations should use `ReflexSourceFpsCap` through the UI |
| `FixedOutputFpsCap` | `0` | Legacy fixed-output setting migrated in memory when the current cap key is absent |

| `RaiseFrameCeiling` | `0` | Raises an old Streamline plugin's compiled hard limit to 6x. Off by default because that breaks some games; the stale device-limit bypass needed by STALKER 2 is always applied |
| `RuntimeSelectionMode` | `0` | `0` preserves the game's runtime policy, `1` disables OTA/downloaded plugins to prefer local files, and `2` forces the NVIDIA OTA flags so Streamline may load NVIDIA's latest downloaded plugins. slInit's flags change, and NVIDIA's Streamline override (`SL_DLSS_OVERRIDE`, the NVIDIA app's setting) is answered on (`2`) or off (`1`) in this game only; no file is copied or replaced and the driver profile is not changed. On the Quality page since 1.12.2, with where the DLSS-G plugin was loaded from; restart required |
| `HDRCompatibilityMode` | `0` | `0` is **Native** (default for new configurations), `1` forces UI Composition, `2` enables **Automatic Guard + UI Composition (HDR compatibility)**, and `3` enables Final Color Fallback; existing saved values remain unchanged |
| `DlssSuperResolutionPreset` | `0` | DLSS Super Resolution preset applied during play: `0` keeps the game's presets; `10`-`13` select J, K, L or M. Streamline games apply it at once; games that create DLSS through NGX use it when they recreate DLSS. Since 2.0.0 a preset chosen here wins over the NVIDIA App's preset override, in this game only; the driver profile is not changed. NVIDIA's DLSS reads that override once, at start, so when it is set the first choice needs a game restart |
| `DlssRayReconstructionPreset` | `0` | DLSS Ray Reconstruction preset applied during play: `0` keeps the game's presets; `4`-`6` select D, E or F (F is the DLSS 4.5 model). Only games that pass Ray Reconstruction presets to Streamline. Since 2.0.0 it wins over the NVIDIA App's override as the setting above does |
| `DlssFrameGenerationPreset` | `0` | 1.12.2. DLSS Frame Generation preset: `0` keeps the game's or driver profile's preset; `1`-`3` select A, B or C. Answered to NVIDIA's runtime when it reads the driver profile in this game only; the driver profile is not changed. NVIDIA's runtime logs that A turns UI recomposition off and B turns it on. Since 2.0.0 a change in the panel restarts frame generation with the new preset; a game restart is still needed on RTX 20/30, in Vulkan games, with Add frame generation and with files that are not recognized |
| `DepthEdgeGuardLevel` | `0` | Optional depth-edge tuning: `0` keeps the game value; `1`-`4` select progressively lower separation thresholds |
| `Rtx50QualityFixes` | `0` | RTX 50 only, experimental: `1` applies the validated warp blend (the thin-geometry and HUD-edge quality fix) to the provider's sm_120 kernel. RTX 50 cards otherwise leave the DLSS-G provider untouched, because the other quality fixes target Ada kernels the RTX 50 does not run. Restart required |

`[DLSSG] ForceBorderless=1` in `MFGAdaUnlock.ini` beside the game still serves
the DLSS-G backend's window as borderless. Since 1.7 it is no longer in the
panel; it is read once when the game starts.

The full geometry V3 ptxas payload is larger than the provider's original Ada
cubin slot. Builds that deliberately include this research payload never write
past that slot: after exact provider, fatbin, cubin fingerprint, slot-size and
descriptor validation, the addon copies the fatbin into a bounded allocation,
replaces only the matching cubin entry, and redirects the provider's exact
fatbin descriptor references. If that redirect cannot be established safely,
geometry falls back independently to V2, then V1, then native. The V3.2 Local
artifact has 39,552 bytes of `.text`; the Temporal artifact has 41,216 bytes of
`.text` and a 45,360-byte cubin. Both use 40 registers and 7,776 bytes of shared
memory, with zero stack, local memory and spills. `nvdisasm` confirms that Local
contains no global memory instruction and Temporal contains eight global loads
(including exactly two confidence-byte reads) plus two confidence-byte writes.
The V3.2 warp program is bit-identical to V3.1, uses 48 registers and has zero spills;
profile GPU and Reflex latency before treating the temporal mode as validated
for a game.

If a game has its own multiplier selector, leave `ForceMultiplier` at `0` and use
the game's setting. A fixed value is an absolute override: for example, if the
game requests 4x and the addon is set to 2x, the downstream request becomes 2x.
Dynamic MFG retains priority while it is active. After changing the fixed value,
the panel reports it as pending until the game submits its next enabled
`slDLSSGSetOptions` call; toggling Frame Generation off/on forces most games to
submit one. The panel lists the game's request, the addon's fixed request, and
the effective downstream request separately.

> **First launch after installation or update:** After installing or updating
> the addon, the first launch may perform DLSS-G kernel compilation and exhibit
> temporary stutter or uneven pacing. Restart the game once before evaluating
> performance or image quality.

## Performance overlay and diagnostics (MFGAdaUnlock.ini)

1.11.0. Written to `MFGAdaUnlock.ini`; the `[Overlay]` keys apply at once and have controls under **General → Performance overlay**.

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[Overlay]` | `PerfOverlay` | `0` | Shows the performance overlay over the game, also with the ReShade menu closed |
| `[Overlay]` | `PerfOverlayLevel` | `1` | `0` Minimal (frame rate), `1` Standard (adds frame times, lows, hitches and the frame generation status), `2` Full (adds a frame time graph, latency, GPU time and video memory) |
| `[Overlay]` | `PerfOverlayCorner` | `0` | `0` top left, `1` top right, `2` bottom left, `3` bottom right |
| `[Overlay]` | `PerfOverlayScale` | `100` | Text size in percent of ReShade's font, `50`–`200` |
| `[Overlay]` | `PerfOverlayOpacity` | `70` | Background opacity in percent; `0` draws the text only |
| `[Overlay]` | `PerfOverlayKey` | `121` | Windows virtual-key code of the shortcut (`121` = F10); `0` turns the shortcut off. In the panel, click the key and press the new one, with its modifier held (Backspace: none) |
| `[Overlay]` | `PerfOverlayModifier` | `1` | Key held with the shortcut: `0` none, `1` Shift, `2` Ctrl, `3` Alt |
| `[Panel]` | `Window` | `1` | Floating panel (1.12.2): MFG Unlock's own window over the game, outside ReShade's menu, opened with the shortcut below. The ReShade tab stays. Applies at once |
| `[Panel]` | `WindowKey` | `36` | The floating panel's key, as a Windows virtual-key code (`36` Home, `120` F9); `0` turns the shortcut off. In the panel, click the key and press the new one, with its modifier held (Backspace: none) |
| `[Panel]` | `WindowModifier` | `2` | Key held with it: `0` none, `1` Shift, `2` Ctrl, `3` Alt. Ctrl by default (Ctrl+Home), so ReShade's Home does not open its menu too; with none, Shift, Ctrl and Alt must be up |
| `[Panel]` | `WindowScale` | `100` | The floating panel's size in percent, `50`–`250`: text and controls together. Larger for a TV across the room |
| `[DLSSG]` | `AddFrameGeneration` | `0` | Add frame generation: for a game that has none. Since 2.0.0 also for D3D11, D3D12 and Vulkan games without DLSS, with every method ([details](add-frame-generation.md)). Needs a restart |
| `[SceneFeed]` | `FrameGeneration` | `1` | 2.1.0, games without DLSS: `0` leaves DLSS or DLAA alone, with no generated frames. DLSS-G and XeMFG DLSS-G only; `AddFrameGeneration` stays on. Applies at once |
| `[SceneFeed]` | `Force` | `0` | 2.1.0: `1` lets Add frame generation find the depth and motion by itself in a game that has DLSS of its own but is played without it. Not in the panel. Needs a restart |
| `[SceneFeed]` | `Dlss` | `1` | 2.0.0, games without DLSS: DLSS on the game's picture (in the place of its FSR or XeSS, or as anti-aliasing when there is no upscaler). DLSS-G and XeMFG DLSS-G only. Applies at once |
| `[SceneFeed]` | `DlssMode` | `performance` | 2.0.0: `quality`, `balanced`, `performance` and `ultra_performance` ask the engine for a lower resolution, in the engines the addon knows; `dlaa` keeps the screen's. In other games DLSS follows the resolution the game draws at. Applies at once |
| `[SceneFeed]` | `GameSpeed` | `1` | 2.0.0: holds a game whose physics follow its frame rate at the rate they are right at (Fallout 4: 60 FPS); generated frames come on top. The panel shows it only in such a game. Applies at once |
| `[DLSSG]` | `HostGameReflex` | `1` | Add frame generation: `0` holds back the game's own NVAPI Reflex calls while MFG Unlock's Streamline runs Reflex. Leave unset unless asked |
| `[DLSSG]` | `StreamlineFolder` | empty | Add frame generation (1.12.2): the folder of MFG Unlock's own Streamline files, absolute or relative to the game's exe, when it is not `MFGUnlock-Streamline` beside the game's exe, beside the addon, or one or two folders above the exe (a port's launcher folder). The panel shows the folder in use; read at startup |
| `[DLSSG]` | `LiveSwitch` | `0` | Experimental (1.12.2): changing the method between NVIDIA DLSS-G and XeMFG DLSS-G applies without a restart. Frame generation turns off for a moment while the game's Streamline creates it again with the other generator; if the new one produces no frame within 10 s, it goes back. Needs the game's own DLSS-G on D3D12, XeMFG DLSS-G's files and `XmxSaveVram=1`; XeMFG, Vulkan and RTX 20/30 keep the restart. Back on NVIDIA DLSS-G, XeMFG DLSS-G's copies are freed (about 170 MiB at 1440p), but Intel's XeFG context has no way to be destroyed and stays in video memory until the game restarts (the panel says so). Read at startup |
| `[Diagnostics]` | `CrashDump` | `0` | Writes `MFGAdaUnlock-crash.txt` and a dump on a crash, and a dump with `MFGAdaUnlock-hang.txt` when the game stops responding inside a call MFG Unlock watches. The hang record's text file is written either way |

## DLSS 5 neural rendering (MFGAdaUnlock.ini)

1.12.0. The **DLSS 5** tab writes these keys. `Enabled` needs a game restart; the others apply at once.

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[DLSS5]` | `Enabled` | `0` | Runs NVIDIA's DLSS 5 neural rendering on the game's frames. Needs `nvngx_dlssnr.dll` beside the game's exe (or `RuntimePath`) |
| `[DLSS5]` | `RuntimePath` | empty | Full path of `nvngx_dlssnr.dll` when it is not beside the game's exe |
| `[DLSS5]` | `Network` | `0` | `0` the current network, `1` the original one |
| `[DLSS5]` | `Style` | `0` | `0` Default, `1` Natural, `2` Cinematic |
| `[DLSS5]` | `Intensity`, `LocalTone`, `LocalStructure`, `Skin` | `100` | Strength of the effect and of its parts, `0`–`200` percent |
| `[DLSS5]` | `ProtectHud` | `1` | Lets NR mask the HUD it recognizes |
| `[DLSS5]` | `Scale` | `100` | NR's resolution in percent of the output, `25`–`100`; `50` costs about a quarter |
| `[DLSS5]` | `Passes` | `1` | NR again on its own result, `1`–`3`; each pass costs about as much as the first |
| `[DLSS5]` | `Pass2Follow`, `Pass3Follow` | `1` | 1.12.2: pass 2 (3) runs with pass 1's model and look. `0` gives it its own, from the keys below; the panel copies pass 1's values into them when Follow is turned off |
| `[DLSS5]` | `Pass2Network`, `Pass2Style`, `Pass3Network`, `Pass3Style` | `0` | 1.12.2: the model and style of pass 2 (3), as `Network` and `Style`. Read only while its Follow is `0` |
| `[DLSS5]` | `Pass2Intensity`, `Pass2LocalTone`, `Pass2LocalStructure`, `Pass2Skin` (and `Pass3…`) | `100` | 1.12.2: the strengths of pass 2 (3), `0`–`200` percent, as pass 1's. A lower `Intensity` and `LocalTone` on the later pass keep two passes from oversaturating |
| `[DLSS5]` | `Budget` | `0` | 1.12.1: a GPU time for NR in ms, `0`–`20`; NR's resolution follows it (down to 50%, up to `Scale`). `0` off |
| `[DLSS5]` | `Silhouettes` | `0` | 1.12.1: how much NR's change gives way at the edges of things moving against what is behind them (trails, halos), `0`–`100`. Needs the game's motion vectors and depth. `0` off |
| `[DLSS5]` | `HookPoint` | `0` | Where NR runs: `0` Auto, `1` after the game's upscaler only, `2` Present |
| `[DLSS5]` | `Motion` | `0` | Motion for NR: `0` Auto (the game's vectors, else estimated from the image), `1` the game's only, `2` off |
| `[DLSS5]` | `TaaFinder` | `0` | Before Present: looks for the game's own TAA motion vectors and depth (experimental; restart) |
| `[DLSS5]` | `Stability` | `60` | Keeps part of earlier frames' result where nothing moved, against flicker, when NR has no motion, `0`–`100` |
| `[DLSS5]` | `PaperWhite` | `0` | HDR: the brightness of SDR white in nits; `0` follows Windows' SDR content brightness |
| `[DLSS5]` | `ToggleKey`, `CompareKey` | `119`, `118` | Virtual-key codes of the on/off and compare keys (F8, F7); `0` turns a key off. In the panel, click the key and press the new one, with its modifier held (Backspace: none) |
| `[DLSS5]` | `KeyModifier` | `2` | Key held with them: `0` none, `1` Shift, `2` Ctrl, `3` Alt |
| `[DLSS5]` | `VramMargin` | `512` | MiB of video memory kept free; below it NR pauses and frees its memory |
| `[DLSS5]` | `Coexist` | `0` | With another DLSS 5 add-on loaded: `0` MFG Unlock's NR stands aside, `1` runs anyway |
| `[DLSS5.Looks]` | look name | | Looks saved from the tab |
| `[Diagnostics]` | `ForceDRED` | `0` | Also: on a device loss, the unfinished command lists and the page fault in the log, and the process' exceptions with their stacks |

## Frame Warp (MFGAdaUnlock.ini)

1.13.0. The **Latency** page's Frame Warp section writes these keys. `Enabled` needs a game restart; the others apply at once. See [framewarp.md](framewarp.md).

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[FrameWarp]` | `Enabled` | `0` | WIP. Turns each frame, just before it is shown, to the mouse's newest position (NVIDIA Reflex 2 Frame Warp) |
| `[FrameWarp]` | `RuntimePath` | empty | Full path (or folder) of `nvngx_latewarp.dll` when it is not beside the add-on or the game's exe, or in THE FINALS |
| `[FrameWarp]` | `MaxDegrees` | `10` | The largest turn of one frame, `1`–`30` degrees |
| `[FrameWarp]` | `KeepHud` | `1` | Keeps the HUD still when the game tags its picture without the HUD and its HUD layer to Streamline |
| `[FrameWarp]` | `MaxLeadMs` | `20` | Panel (live). How far past the camera a frame was drawn with it may be turned, `0`–`200` ms (`0` for no limit). Shortened by itself in quick turns so one frame turns at most `MaxDegrees` |
| `[FrameWarp]` | `GeneratedMouseOnly` | `1` | INI only. `1` (the default) turns the frames frame generation makes by the mouse alone, from their own camera, rather than to the game's newer cameras. The warp is a turn only and smaller, so fewer holes behind near things and narrower edges, and less latency taken back |
| `[FrameWarp]` | `ThirdPersonLeadMs` | `8` | INI only. The lead while the camera circles the player (third person, found from the game's camera positions), `0`–`200` ms. The camera moves as it turns there, and a shorter lead keeps the edges and the halo around the player small |
| `[FrameWarp]` | `Holes` | `1` | INI only. Fills the holes the camera's moving opens behind near things (the player in third person) from the real frames before and after, where they show that spot. `0` leaves them to NVIDIA's runtime. Needs the game's picture without the HUD |
| `[FrameWarp]` | `HoldNearCm` | `75` | INI only. Holds in place what is nearer than this many cm (the weapon), `0`–`500`. `60` when `ViewModel` is on |
| `[FrameWarp]` | `HoldGrowPx` | `2` | Panel (live). A margin around what stays in place (the weapon in first person, the player in third person with `ThirdPersonHold`), `0`–`64` px. It takes in what the game draws beside them without depth, such as a sight's glow or the tips of the hair, which otherwise turn with the scene and come apart from them. The scene inside the margin does not turn. `0` off |
| `[FrameWarp]` | `ThirdPersonHold` | `1` | Panel (live). In third person, holds in place what is about as near as the player (the point the camera circles, times 1.3), as `HoldNearCm` holds the weapon, so her hair and edges do not come apart from her. The floor near the camera can be held too; `Debug` shows what is held |
| `[FrameWarp]` | `HoldMoving` | `1` | Panel (live). Holds what moves with the camera too, found from the game's motion vectors (the weapon, the hands, the player in third person, a sight's glow): where the camera's own motion moves the scene, the motion vector says the pixel stays. Also found from the picture without the HUD, near what is held: what keeps its colour on screen while the scene behind it, moved by the camera, would have brought another (a sight's glow with neither depth nor motion vectors; needs `KeepHud` and a game that tags that picture). By the motion vectors in third person only (in first person the depth finds the weapon, and the floor at the feet was held too). Looked for while the camera turns, within twice the hold's distance, and only in games that tag their motion vectors for frame generation. In third person what was found is remembered where it was on screen, fading to half in 0.15 s, so the parts found in different turns add up; in first person it is not (the depth finds the weapon, and a swaying weapon left a trail held still). `Debug` shows what is held |
| `[FrameWarp]` | `Background` | `0` | INI only, read at start. Off by default: in Cyberpunk 2077 it still painted the kept scene over parts of the weapon (2026-12-15). Keeps the scene behind what is held (the weapon, the player in third person) from the frames before: each new frame stores its picture without the HUD and its depth where nothing is held, and where something is, what was kept a frame before, followed with the camera. Where the turn brings that scene out beside what is held (never over what is near in the picture drawn), it is shown from there instead of the smear NVIDIA's runtime makes up. Forgotten when a frame is missed or the camera cuts. Needs `KeepHud` and a game that tags its picture without the HUD. `Debug` shows it yellow. || `[FrameWarp]` | `ViewModel` | `0` | INI only. `1` lays the weapon over the warp unmoved, as the HUD is, and fills the scene behind it from the next real frame |
| `[FrameWarp]` | `TraceCsv` | `0` | INI only. `1` writes each present to `MFGUnlock-FrameWarp-trace.csv` beside the INI (up to 100000 rows). Read it with `tools/framewarp_trace_check.py` |
| `[FrameWarp]` | `Debug` | `0` | Panel (live). Tints what was warped, to see where the warp runs: held green, the HUD found magenta, the edge strip orange, holes filled from the next real frame blue, from the one before cyan |
