// SPDX-License-Identifier: MIT
// Force-included (/FI) in every file of the scene feed. The feed and the XeMFG runtime (xemfg/vendor) come from
// the same project and share helper names. Both live in one DLL, so the feed's copies get names of their own here
// instead of being edited one by one.
#pragma once
#define single_overlay sf_single_overlay
#define single_module sf_single_module
#define standalone_ui sf_standalone_ui
#define optiscaler_host sf_optiscaler_host
#define latency_probe sf_latency_probe
#define latency_probe_ring sf_latency_probe_ring
#define ampere_provider_arch sf_ampere_provider_arch
#define dlssg_provider_policy sf_dlssg_provider_policy
#define frame_telemetry sf_frame_telemetry
#define session_diagnostics sf_session_diagnostics
#define diagnostic_paths sf_diagnostic_paths
#define protected_pointer sf_protected_pointer
#define caller_scoped_import sf_caller_scoped_import
#define d3d12_fence sf_d3d12_fence
#define xess_d3d12 sf_xess_d3d12
#define xess_mod sf_xess_mod
#define dlssg_preset sf_dlssg_preset
#define xess_vulkan sf_xess_vulkan
#define engine_module sf_engine_module
#define dxvk_module sf_dxvk_module
#define xess_policy sf_xess_policy
#define xemfg_standalone sf_xemfg_standalone
// MinHook is one copy for the whole DLL: the feed's calls go through shim_minhook.cpp, which takes the lock every
// patch of the addon takes, and detours our own detour when another part of the addon already took the function.
#define MH_CreateHook sf_MH_CreateHook
#define MH_EnableHook sf_MH_EnableHook
#define MH_DisableHook sf_MH_DisableHook
#define MH_RemoveHook sf_MH_RemoveHook
#define MH_QueueEnableHook sf_MH_QueueEnableHook
#define MH_ApplyQueued sf_MH_ApplyQueued
