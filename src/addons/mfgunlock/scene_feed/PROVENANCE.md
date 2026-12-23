# Scene feed: where it comes from

`vendor/` is the scene feed of [MFG-Unlocker](https://github.com/dashdogy/MFG-Unlocker) by dashdogy (MIT, © 2026 Michael Robles), v1.8.1, commit `18bd782`: `source/native/scene_feed`, `source/native/game_inputs` and the headers they include, with `xess/vulkan/dlss_vk_parameters.h` and `xess/vulkan/vk_input_*`. The licence is `vendor/LICENSE.dashdogy.txt`. The tests in `tests/scene_feed/` come from the same commit; only their `CMakeLists.txt` is ours. (`tests/scene_app.cpp`, `tests/scene_vk_app.*` and `tests/scene_feed_app_tests.py` are ours.)

Ours: `feed_host.*` (what MFG Unlock sees of the feed), `feed_chain.cpp` (the DLSS-G route's swap chain, in place of upstream's `dxgi.dll` proxy), `feed_vulkan.cpp` (the Vulkan entry points: upstream's tags from `overlay_vulkan.cpp`, placed on `vulkan-1.dll`'s exports), `shim_version.cpp`, `../ngx11_hooks.hpp` (NGX's DirectX 11 calls), `../sl_exit.hpp`, `shim_impl.cpp`, `shim_minhook.cpp` and `shim/` (stand-ins for the parts of upstream's product the feed calls), `../hook_chain.hpp`, `../addon_scene_feed.inl`, `../feed_panel.hpp`, `../xemfg/native_scene_feed.*`.

Changes in `vendor/`, each marked "MFG Unlock" in the file where the reason is not obvious:

- `overlay_native.h`: `OwnerDevice`. ReShade hooks `ID3D12Resource::GetDevice`, which then answers with ReShade's wrapper; the comparisons with the native device in `live_d3d12.cpp`, `live.cpp` use this instead.
- `scene_feed/live_d3d12.cpp`: an aliasing barrier that names no resource, on a compute list, is not "every target is gone". DLSS-G records them on its own queue while the game draws, and the depth went missing for a frame several times a second.
- `scene_feed/live_compose.*`, `shaders/compose.hlsl`: `Inputs::generatorReversed` (bit 16 of the fill flags) publishes the depth in the convention the XeMFG output was made with, so a game with the other convention needs no restart.
- `scene_feed/live_bridge.cpp`: the D3D12 device and queue of the DirectX 11 bridge exist twice, native for the feed's work and wrapped for the swap chain ReShade attaches to.
- `scene_feed/live.cpp`: on only with "Add frame generation"; a DirectX 12 or Vulkan game with `nvngx_dlss.dll` is left to `sl_host.hpp` and `xemfg/sl_vulkan.cpp` (`GameHasDlss`); calls from the game are unwrapped.
- `scene_feed/seat_dlssg.cpp`: MFG Unlock's Streamline folder and project id, and its hooks on the interposer before `slInit`; the DLSS options are sent again when the panel's preset changes.
- `game_inputs/game_inputs.cpp`: MFG Unlock's own folders and its own `libxess_fg.dll` are not the game's.
- `scene_feed/shaders.cmake`: the `fxc.exe` this build already found.

Not used: OptiScaler's input (`live_opti`, `opti_ngx`: the shim answers "not there") and the FromSoftware frame limit.
