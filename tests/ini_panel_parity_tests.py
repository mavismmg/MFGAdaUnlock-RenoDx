"""Every setting the addon reads must have a control in the panel (plan 1.8, D.3)."""
import re
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1] / 'src' / 'addons' / 'mfgunlock'
text = ''.join(p.read_text(encoding='utf-8', errors='ignore') for p in root.rglob('*')
               if p.suffix in ('.cpp', '.hpp', '.inl', '.h') and 'vendor' not in p.parts)

# Not settings: written by the addon itself, or replaced by a key that has a control.
INI_EXEMPT = {('XeFG.Learned', 'Executable'),
              # Test only (1.8.3): simulates an RTX 20/30 for XMX's pre-Ada path.
              ('DLSSG', 'SimulatePreAda'),
              # Test only (1.10.0): fails NGX's requirements query under SimulatePreAda=2.
              ('DLSSG', 'SimulateRequirementsFailure'),
              # Diagnostics for a tester (1.10.1, plan item 4): logs the passes after DLSS SR.
              ('DLSSG', 'HudTrace'),
              # Escape hatch (1.11.0, H2): lets a game's own NVAPI Reflex through while the host runs.
              ('DLSSG', 'HostGameReflex'),
              # A path (1.12.0, DLSS 5): the runtime's location when it is not in one of the usual places.
              ('DLSS5', 'RuntimePath'),
              # Reflex is the only output there is (1.13.1): the Latency page shows it, there is nothing to choose.
              ('DLSSG.Latency', 'Output'),
              # A path (1.13.0, Frame Warp): nvngx_latewarp.dll when not in one of the usual places.
              ('FrameWarp', 'RuntimePath'),
              ('FrameWarp', 'HoldNearCm'),
              # Tuning while Frame Warp is tested (1.13.0): how far past the camera drawn a frame is turned.
              # The lead while the camera circles the player, and the holes behind near things (1.13.0, tuning).
              ('FrameWarp', 'ThirdPersonLeadMs'),
              ('FrameWarp', 'GeneratedMouseOnly'),
              ('FrameWarp', 'Background'),
              ('FrameWarp', 'Holes'),
              # The weapon as a layer over the warp, and a trace of each present (1.13.0, tuning while tested).
              ('FrameWarp', 'ViewModel'),
              ('FrameWarp', 'TraceCsv'),
              # A path (1.12.2, item 5): MFG Unlock's Streamline folder when not beside the game or the addon;
              # the panel shows the folder in use.
              ('DLSSG', 'StreamlineFolder'),
              # The standalone's early loading (1.13.0): in MFGUnlock-Core.ini, set by the add-on itself
              # (RTX 20/30) or by the panel's early-loading button.
              ('MFGUNLOCK', 'EarlyLoad')}
RESHADE_EXEMPT = {
    'DisocclusionGuardLevel',   # migrated to DepthEdgeGuardLevel
    'DynamicReflexSourceCap',   # migrated to ReflexSourceFpsCap
    'FixedOutputFpsCap',        # migrated to ReflexSourceFpsCap
    'ForceOTAPlugins',          # migrated to RuntimeSelectionMode
    'HDRUIRecomposition',       # migrated to HDRCompatibilityMode
    'SilhouetteBoundaryGuard',  # migrated to BoundaryArtifactMitigationMode
}
key = r'L"([\w.]+)",\s*L"(\w+)"'
read = set(re.findall(r'GetPrivateProfile(?:Int|String)W\(\s*' + key, text))
read |= set(re.findall(r'Read(?:Bool|Choice)\(' + key, text))
written = set(re.findall(r'\{' + key, text))
written |= set(re.findall(r'WritePrivateProfileStringW\(' + key, text))
missing = sorted(read - written - INI_EXEMPT)

reshade_read = set(re.findall(r'get_config_value\(\s*nullptr,\s*kConfigSection,\s*"(\w+)"', text))
reshade_written = set(re.findall(r'set_config_value\(\s*nullptr,\s*kConfigSection,\s*"(\w+)"', text))
reshade_missing = sorted(reshade_read - reshade_written - RESHADE_EXEMPT)

if len(read) < 30 or len(reshade_read) < 30:
    sys.exit(f'the scan found too few keys ({len(read)}, {len(reshade_read)}): the patterns are stale')
if missing or reshade_missing:
    sys.exit(f'settings without a panel control: {missing} {reshade_missing}')
print(f'{len(read)} INI and {len(reshade_read)} ReShade keys have panel controls')
