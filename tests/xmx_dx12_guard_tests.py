# SPDX-License-Identifier: MIT
"""1.10.0 (plan XMX/Vulkan/VRAM, section 1): XMX on Direct3D 12 works today, and
the Vulkan and forced frame generation work must not change it. This fails when
its two files change. A change that is meant (and approved) updates the hashes
below in the same commit, with the reason in the commit message.
"""
import hashlib, pathlib, sys

root = pathlib.Path(__file__).resolve().parents[1] / 'src' / 'addons' / 'mfgunlock'
PINNED = {
    # 603a4fa: passive copy-size counters for the VRAM measurement.
    # 1.10.0 (user-approved): XeFG UI composition opt-in (XmxUiComposition); the Streamline host's HUD fix
    # (xmx_hud_composite.hpp, its own HUD-less copy, HUD debug); Metro Exodus HDR fix (only a copy captured for
    # this frame, composition only at the back buffer's size); the composition follows the panel's HUD fix; 1.10.0 rename XMX -> XeMFG DLSS-G in a message.
    # 1.10.1 (user-approved, plan item 9): the HUD composition only with a HUD-less color of the back
    # buffer's format family, and a guard that turns it off when most of the screen counts as HUD (RenoDX
    # in Phantom Blade Zero, NTE, Wuthering Waves); its state goes to the support report (xmx_hud).
    # 1.12.2 (user-approved, item 3, live switch; tested in Cyberpunk 2077): g_reset_history, set by a live
    # switch to XMX, and FreeCopies, called once a live switch back to NVIDIA's DLSS-G is confirmed. Both act
    # only with [DLSSG] LiveSwitch=1 (off by default).
    # 1.13.0 (user-approved, Frame Warp): g_generated_hudless, a hook that gets each generated frame's picture
    # before the HUD composition; set only when [FrameWarp] Enabled=1 at load, otherwise null and unchanged.
    'xmx_generator.hpp': '8c5395d1d14fbe17325affba06c31c6ca4b12bd614b4e9407861701e2db7c65b',
    # 1.10.0 (user-approved): EvaluateWithoutNvidia, NGX's own Evaluate for XMX's handle when
    # NVIDIA's unused feature is not created (addon_provider.inl, [DLSSG] XmxSaveVram).
    # 1.12.2 (user-approved, item 3): Attach skips the nvngx_dlssg hooks with LiveSwitch=1 and XmxSaveVram=1,
    # so NVIDIA's generator stays usable for a switch back; unchanged with LiveSwitch=0.
    'xmx_hook.hpp': '25b5a4dd559fd7d420d10547a88bca83fac27a370db58e926735fd51eb4bf734',
}
failed = False
for name, pinned in PINNED.items():
    digest = hashlib.sha256((root / name).read_bytes().replace(b'\r\n', b'\n')).hexdigest()
    if digest != pinned:
        print(f'FAIL: {name} changed ({digest}); XMX on D3D12 is guarded, see the docstring')
        failed = True
if failed:
    sys.exit(1)
print('PASS: the D3D12 XMX files are unchanged')
