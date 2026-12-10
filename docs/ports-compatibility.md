# PC ports and recompilations: what to expect from MFG Unlock

Status as of 3 December 2026. This table comes from reading each project's public
repository page (README, file list, release notes). Nothing was downloaded or run,
and no row has been tested in game. "Not stated" means the repository does not say.
The projects are GPL or MIT. They are reference only: no code from them is in MFG
Unlock.

Every project below renders with **Vulkan**. MFG Unlock reaches a Vulkan game only
when ReShade is installed as the Vulkan layer (ReShade's installer, Vulkan option).
Its Vulkan paths are listed in [add-frame-generation.md](add-frame-generation.md) and
[settings.md](settings.md).

## How to read the "Route" column

- **Native DLSS-G**: the game ships NVIDIA frame generation. MFG Unlock works on it
  as in any other game: multiplier, multi-frame gate on RTX 40, Dynamic MFG ceiling,
  frame generation preset.
- **Add frame generation**: the game has DLSS Super Resolution but no DLSS frame
  generation. MFG Unlock starts its own Streamline (`MFGUnlock-Streamline`), or XeMFG
  when that backend is selected. Both need the game's DLSS SR call for motion vectors
  and depth.
- **DLSS 5 (Present)**: without DLSS SR in the game, DLSS 5 can still run on the
  finished image (on Vulkan, in ReShade's Present), without the game's motion
  vectors and depth.
- **None expected**: no DLSS input that MFG Unlock could use.

## Table

| Game | Project | Kind | Upscalers / frame generation in the project | HDR | Route for MFG Unlock | Notes |
|---|---|---|---|---|---|---|
| The Last Guardian | [HayatoG/tlg_pc](https://github.com/HayatoG/tlg_pc) | Native port (shadPS4 video core), GPL-2.0 | None yet; FSR/DLSS on its roadmap (#6). RCAS/CAS sharpening, SMAA | Not stated | DLSS 5 (Present). Frame generation: none expected | Windows build "not yet tested in game" per its README |
| Shadow of the Colossus | [AjncSystem/ShadowOfTheColossus-PC](https://github.com/AjncSystem/ShadowOfTheColossus-PC) | Native port (bloodborne_pc style), GPL-2.0 | DLSS SR (RTX 20+), DLSS-G (RTX 40/50; 2x–6x on RTX 50), FSR 4.1 / 3.1, FSR 3 FG | HDR10 (experimental) | Native DLSS-G. On RTX 40, the gate is what gives 3x and above | Whether DLSS-G goes through Streamline (sl.interposer.dll) or straight through NGX: not stated. HDR10 is fine for DLSS-G |
| Bloodborne | [Supermedo/bloodborne_pc](https://github.com/Supermedo/bloodborne_pc) | Native port (fork of deadinside28's bbport, shadPS4 renderer), GPL-2.0 | DLSS SR (bbport_dlss bridge, RTX 20+), FSR 3.1 / 4, FSR 3.1 FG, AMD ML-FG (RX 9000) | Not stated | Add frame generation (Vulkan host or XeMFG), when its DLSS bridge calls NGX the standard way | Launcher `Bloodborne.exe`; the game runs from `bin\bb-probe.exe`, so MFG Unlock's ini and `MFGUnlock-Streamline` belong in `bin\`. Since 1.12.2, a `MFGUnlock-Streamline` beside the launcher (one level up) is found too. Turn the port's own frame generation off |
| Bloodborne (path tracing) | [Joaovitor404silva/bloodborne-pc-path-tracing](https://github.com/Joaovitor404silva/bloodborne-pc-path-tracing) | Add-on to Supermedo's port; **archived**, GPL-2.0 | As above, plus DLSS Ray Reconstruction (nvngx_dlssd) | Not stated | As above | With Ray Reconstruction, the game's upscale is a DLSS-RR call rather than DLSS SR. DLSS 5's "after the upscaler" route may then not see it and fall back to Present |
| Bloodborne (Lantern Engine) | [LRF17/LanternEngine-NativePlusHDR](https://github.com/LRF17/LanternEngine-NativePlusHDR) (fork of Awakenchan/LanternEngine), GPL-3.0 | Native port engine | DLSS SR, DLSS frame generation (RTX 40/50), FSR 4.1.1 / 3.1, FSR 3.1 FG; XeSS untested | HDR10, **scRGB fallback** (FP16) | Native DLSS-G | With the scRGB fallback, DLSS-G generates nothing; MFG Unlock's chain card says so (1.12.2) and points to XeMFG. ReShade add-ons go in `engine\out`. Per its README, ReLimiter and Display Commander crash Lantern when Vulkan starts with DLSS frame generation; ReShade alone works. Lantern skips its own Streamline when OptiScaler is loaded |
| Zelda: Ocarina of Time | [arnaudcouturier/rekarina](https://github.com/arnaudcouturier/rekarina) | Static recompilation, GPL-3.0 | DLSS SR / DLAA, DLSS frame generation through Streamline, FSR 4.1 / 3.1 / 1; tracked motion vectors | HDR10, through RenoDX built into the project | Native DLSS-G | It already uses RenoDX for HDR: do not add a second RenoDX HDR mod on top |
| Donkey Kong Bananza | [Lucas-blip-png/dkb-pc-recomp](https://github.com/Lucas-blip-png/dkb-pc-recomp) | Static recompilation (from TotK Recomp), GPL-3.0+ / MIT | DLSS and FSR 3.1 / 4 upscaling; frame generation with `frame_gen_by = dlss` on RTX 40+ (0.5.3); per-object motion vectors | Not stated | Native DLSS-G (likely) | Whether its DLSS frame generation uses Streamline: not stated. Exe `dkb.exe`, settings `dkb.ini`. Latest release 0.5.7 (3 Dec 2026) |
| Mario Kart World | [adriadam10/mkw-recomp](https://github.com/adriadam10/mkw-recomp) | Recompilation, MIT | DLSS SR and frame generation, FSR 3.1, Reflex, and frame generation of its own engine | Automatic when the display is HDR (format not stated) | Native DLSS-G, when its DLSS frame generation is chosen | With its own engine's frame generation, MFG Unlock has nothing to act on. Use one frame generation at a time |
| Demon's Souls (PS5) | [todojuegos67-bot/KytyPS5](https://github.com/todojuegos67-bot/KytyPS5) | **Emulator** (Kyty fork), GPL-2.0 | AMD frame generation (FSR 3, 2x); DLSS not stated | Not stated | DLSS 5 (Present). Frame generation: none expected | The process is `kyty_emulator.exe` (built in `_Build\windows`); MFG Unlock's files go beside it |

## General advice for these projects

- Use one frame generation at a time. When the project's own FSR or AMD frame
  generation is on, turn it off before using MFG Unlock's routes. MFG Unlock names
  other frame generation mods it finds loaded (1.12.2).
- None of these projects mention anti-cheat. MFG Unlock never changes a game's
  Streamline or DLSS files in any case.
- Release builds and folder layouts change often in these projects. When a row no
  longer matches, the support report (General > Frame generation chain) shows what
  MFG Unlock actually found in the game.
