# 32-bit games

Since 2.1.0, experimental. NVIDIA's frame generation and DLSS exist for 64-bit programs only. MFG Unlock runs them in a
second, 64-bit program that works beside the game: the game draws, the helper generates the extra frames and shows
everything in the game's own window.

## What you need

- A 32-bit **DirectX 9** or **DirectX 11** game **without anti-cheat**. Not sure whether it is 32-bit? In the Task Manager's
  **Details** tab, right-click a column header, choose **Select columns** and turn on **Platform**.
- The same graphics card and driver as for MFG Unlock in 64-bit games.
- **[DXVK](https://github.com/doitsujin/dxvk/releases)**, which makes the game draw with Vulkan. Tested with 3.2.1.
- `mfgunlock-32bit.zip` from the release. Do not use the `.addon64` or the standalone here: a 32-bit game cannot load them.

## Install

All files go **beside the game's exe**. If the game already has a file with the same name there, stop: do not replace it
(it may be another mod).

1. From DXVK's **`x32`** folder, copy:
   - DirectX 9 game: `d3d9.dll`;
   - DirectX 11 game: `d3d11.dll` and `dxgi.dll`.
2. From `mfgunlock-32bit.zip`, copy `vulkan-1.dll` and the folder `MFGUnlock-Helper64`.
3. Open `MFGUnlock-Helper64\MFGUnlockHelper64.exe` **once**. It downloads NVIDIA's Streamline files from NVIDIA's release on
   GitHub and checks them. Answer **Yes** in the installer, then press **OK** in MFG Unlock's window.
4. Start the game. Frame generation turns itself on after a few seconds; **Ctrl+Home** opens the panel and **Shift+F10** the
   FPS overlay.

To remove it, delete `vulkan-1.dll`, `MFGUnlock-Helper64`, `MFGUnlock32.log` and DXVK's files.

## What works

- **Frame generation** with NVIDIA's DLSS-G, or with XeMFG (the panel installs Intel's files).
- **DLAA** in games that draw at the screen's resolution. It is antialiasing: the game does not get faster from it.
  To use DLAA alone, turn off **Frame generation** in the panel, under **Add frame generation** (which stays on).
- The panel, its shortcuts, the performance overlay and the support files. While the panel is open the game gets no
  keyboard and mouse.

| Game | API | Card | Result |
|---|---|---|---|
| Tomb Raider (2013) | DirectX 11 | RTX 4070 SUPER | DLSS-G 2x and DLAA |
| Grand Theft Auto IV: The Complete Edition | DirectX 9 | RTX 4070 SUPER | DLSS-G 2x and DLAA |
| The Sims 3 | DirectX 9 | RTX 4070 SUPER | DLSS-G 2x; DLAA only with the game's Edge Smoothing off |

## Limits

- Never in a game with anti-cheat.
- DirectX 9 and 11 only, and only through DXVK. DirectX 8 needs DXVK's `d3d8.dll` too, and was not tried.
- Characters and objects that move on their own can leave trails: these games give no motion vectors, so the camera's
  movement is worked out from the picture.
- With DLSS or DLAA on, the game's interface (text, icons, thin lines) can shimmer slightly or look a little softer.
  `Jitter=0` under `[SceneFeed]` in `MFGUnlock-Helper64\MFGAdaUnlock.ini` avoids it, with rougher edges in the picture.
- DLSS and DLAA need the game's own multisample antialiasing off (**Edge Smoothing** in The Sims 3).
- DLSS-G stops while the game's window is not in front.
- With the panel open, a controller still moves the game.
- ReShade's effects and other mods that are a `d3d9.dll`, `d3d11.dll` or `dxgi.dll` cannot stand beside DXVK's.

## If it does not work

`MFGUnlock32.log`, beside the game, says how far it got:

| The log says | What to do |
|---|---|
| there is no such file | The game does not run on DXVK, or loads another `vulkan-1.dll`. Check step 1, and that the files are DXVK's **x32** ones |
| `no_folder` or `missing_…` | NVIDIA's files are not there: step 3 |
| `the 64-bit helper ended before it was ready` | **Add frame generation** is off in `MFGUnlock-Helper64\MFGAdaUnlock.ini` (`AddFrameGeneration=0`), or an antivirus holds `MFGUnlock-Helper64\winmm.dll` |

For a report, use **Diagnostics → Save support files** in the panel, or send `MFGUnlock32.log` and
`MFGUnlock-Helper64\MFGUnlock-Core.log`.
