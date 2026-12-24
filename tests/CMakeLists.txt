cmake_minimum_required(VERSION 3.27)
project(mfgunlock_tests LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# ModelPort exposes explicitly asserted release-layout STL views to the Intel
# binary. Debug retains _DEBUG, assertions and /Od; iterator wrappers would
# change those wire layouts. Do not silence the layout assertions with NDEBUG.
add_compile_definitions($<$<CONFIG:Debug>:_ITERATOR_DEBUG_LEVEL=0>)
# 1.10.0 (plan 5): the panel's language tables are UTF-8 (Japanese, Korean,
# Chinese); every target that compiles the panel must read them as UTF-8.
add_compile_options($<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
set(RENODX_SOURCE_DIR "" CACHE PATH "Existing RenoDX checkout with dependencies")
if(NOT EXISTS "${RENODX_SOURCE_DIR}/external/Streamline/include/sl.h")
  message(FATAL_ERROR "Set RENODX_SOURCE_DIR to the existing RenoDX build tree")
endif()
enable_testing()
add_executable(config_store_tests config_store_tests.cpp)
target_compile_definitions(config_store_tests PRIVATE NOMINMAX)
add_test(NAME config_atomic_save COMMAND config_store_tests "${CMAKE_CURRENT_BINARY_DIR}/config-checks")
add_executable(latency_marker_policy_tests latency_marker_policy_tests.cpp)
add_test(NAME latency_marker_admission COMMAND latency_marker_policy_tests)
add_executable(xmx_policy_tests xmx_policy_tests.cpp)
target_compile_definitions(xmx_policy_tests PRIVATE NOMINMAX)
add_test(NAME xmx_policy COMMAND xmx_policy_tests)
add_executable(support_files_tests support_files_tests.cpp)
target_compile_definitions(support_files_tests PRIVATE NOMINMAX)
target_compile_features(support_files_tests PRIVATE cxx_std_20)
add_test(NAME support_files COMMAND support_files_tests)
# 1.11.0 (O5): the performance overlay's frame time statistics.
add_executable(perf_stats_tests perf_stats_tests.cpp)
target_compile_definitions(perf_stats_tests PRIVATE NOMINMAX)
target_compile_features(perf_stats_tests PRIVATE cxx_std_20)
add_test(NAME perf_stats COMMAND perf_stats_tests)
# 1.11.0 (R1): the hang record.
add_executable(hang_watch_tests hang_watch_tests.cpp)
target_compile_definitions(hang_watch_tests PRIVATE NOMINMAX)
target_compile_features(hang_watch_tests PRIVATE cxx_std_20)
add_test(NAME hang_watch COMMAND hang_watch_tests)
# 1.10.0 (plan 5): the panel's six languages.
add_executable(i18n_tests i18n_tests.cpp)
target_compile_definitions(i18n_tests PRIVATE NOMINMAX)
add_test(NAME i18n COMMAND i18n_tests)
# 1.12.2 (item 1): the driver profile reads the addon answers (Dynamic MFG ceiling, frame generation preset).
add_executable(drs_setting_tests drs_setting_tests.cpp)
target_compile_features(drs_setting_tests PRIVATE cxx_std_20)
add_test(NAME drs_setting COMMAND drs_setting_tests)
# 1.12.2 (item 2): DLSS 5's per-pass looks.
add_executable(nr_look_tests nr_look_tests.cpp)
target_compile_definitions(nr_look_tests PRIVATE NOMINMAX)
target_compile_features(nr_look_tests PRIVATE cxx_std_20)
target_include_directories(nr_look_tests PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
add_test(NAME nr_look COMMAND nr_look_tests)
add_executable(nr_start_tests nr_start_tests.cpp)
target_compile_definitions(nr_start_tests PRIVATE NOMINMAX)
target_compile_features(nr_start_tests PRIVATE cxx_std_20)
add_test(NAME nr_start COMMAND nr_start_tests)
# 1.13.0 (Frame Warp): the warp's arithmetic; and a probe of NVIDIA's runtime outside any game (not a test: it
# needs nvngx_latewarp.dll and an NVIDIA GPU; latewarp_probe --snippet <path>).
add_executable(frame_warp_tests frame_warp_tests.cpp)
target_compile_definitions(frame_warp_tests PRIVATE NOMINMAX)
target_compile_features(frame_warp_tests PRIVATE cxx_std_20)
add_test(NAME frame_warp COMMAND frame_warp_tests)
add_executable(latewarp_probe latewarp_probe.cpp)
target_compile_definitions(latewarp_probe PRIVATE NOMINMAX UNICODE)
target_compile_features(latewarp_probe PRIVATE cxx_std_20)
target_include_directories(latewarp_probe PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_link_libraries(latewarp_probe PRIVATE d3d12 dxgi dxguid)
# 1.12.2 (item 5): MFG Unlock's Streamline folder and the other frame generation mods.
add_executable(streamline_location_tests streamline_location_tests.cpp)
target_compile_definitions(streamline_location_tests PRIVATE NOMINMAX)
target_compile_features(streamline_location_tests PRIVATE cxx_std_20)
add_test(NAME streamline_location COMMAND streamline_location_tests)
add_executable(fg_conflicts_tests fg_conflicts_tests.cpp)
target_compile_definitions(fg_conflicts_tests PRIVATE NOMINMAX)
target_compile_features(fg_conflicts_tests PRIVATE cxx_std_20)
add_test(NAME fg_conflicts COMMAND fg_conflicts_tests)
add_executable(standalone_install_tests standalone_install_tests.cpp)
target_compile_definitions(standalone_install_tests PRIVATE NOMINMAX)
target_compile_features(standalone_install_tests PRIVATE cxx_std_20)
add_test(NAME standalone_install COMMAND standalone_install_tests)
# 2.0.0: the device interfaces the standalone's core gives out (standalone_device_tests.py, by hand).
add_executable(device_interface_app device_interface_app.cpp)
target_compile_definitions(device_interface_app PRIVATE NOMINMAX)
target_compile_features(device_interface_app PRIVATE cxx_std_20)
target_link_libraries(device_interface_app PRIVATE d3d12 dxgi dxguid)
# 1.12.2 (item 3): the method selector's file check.
add_executable(backend_availability_tests backend_availability_tests.cpp)
target_compile_definitions(backend_availability_tests PRIVATE NOMINMAX)
target_compile_features(backend_availability_tests PRIVATE cxx_std_20)
add_test(NAME backend_availability COMMAND backend_availability_tests)
# 1.12.2 (item 3): the live switch between NVIDIA's DLSS-G and XMX.
add_executable(live_switch_tests live_switch_tests.cpp)
target_compile_definitions(live_switch_tests PRIVATE NOMINMAX)
target_compile_features(live_switch_tests PRIVATE cxx_std_20)
add_test(NAME live_switch COMMAND live_switch_tests)
# 2.0.0: the frame generation preset changed while the game runs.
add_executable(live_settings_tests live_settings_tests.cpp)
target_compile_features(live_settings_tests PRIVATE cxx_std_20)
add_test(NAME live_settings COMMAND live_settings_tests)
# 2.0.0: the depth and motion view, drawn on Windows' software D3D12 device.
add_executable(layer_view_tests layer_view_tests.cpp)
target_compile_definitions(layer_view_tests PRIVATE NOMINMAX)
target_compile_features(layer_view_tests PRIVATE cxx_std_20)
target_link_libraries(layer_view_tests PRIVATE d3d12 dxgi dxguid)
add_test(NAME layer_view COMMAND layer_view_tests)
# 1.10.0 (dashdogy A1): NGX frame generation requirements failures.
add_executable(ngx_requirements_tests ngx_requirements_tests.cpp)
target_compile_features(ngx_requirements_tests PRIVATE cxx_std_20)
add_test(NAME ngx_requirements COMMAND ngx_requirements_tests)
# 1.10.0 (plan XMX/Vulkan/VRAM, item 4): DLSS frame generation in Streamline games without it.
add_executable(force_fg_tests force_fg_tests.cpp)
target_compile_definitions(force_fg_tests PRIVATE NOMINMAX)
target_compile_features(force_fg_tests PRIVATE cxx_std_20)
target_include_directories(force_fg_tests PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME force_fg COMMAND force_fg_tests)
# 1.10.0 (plan XMX/VRAM, item 1): the cost of turning frame generation on.
add_executable(vram_timeline_tests vram_timeline_tests.cpp)
target_compile_features(vram_timeline_tests PRIVATE cxx_std_20)
add_test(NAME vram_timeline COMMAND vram_timeline_tests)
# 1.10.0 (dashdogy B1): the opt-in crash record and dump.
add_executable(crash_record_tests crash_record_tests.cpp)
target_compile_definitions(crash_record_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_compile_features(crash_record_tests PRIVATE cxx_std_20)
add_test(NAME crash_record COMMAND crash_record_tests)
add_executable(streamline_log_tests streamline_log_tests.cpp)
target_compile_definitions(streamline_log_tests PRIVATE NOMINMAX)
target_compile_features(streamline_log_tests PRIVATE cxx_std_20)
add_test(NAME streamline_log COMMAND streamline_log_tests)
add_executable(xemfg_compatibility_tests xemfg_compatibility_tests.cpp)
add_test(NAME xemfg_compatibility_policy COMMAND xemfg_compatibility_tests)
add_test(NAME dependency_repair COMMAND powershell -NoProfile -ExecutionPolicy Bypass
  -File "${CMAKE_CURRENT_SOURCE_DIR}/dependency_repair_tests.ps1" -TestRoot "${CMAKE_CURRENT_BINARY_DIR}/dependency-checks")
option(MFGUNLOCK_BUILD_XEMFG "Build the OptiScaler XeMFG companion and dual backend addon" OFF)
set(ENGINEERING_OFFLINE_PROVIDERS "" CACHE STRING "Explicit local provider/plugin inputs for mutation and profile tests")
# 1.12.2 (item 4): the floating panel's HDR backdrop pass (panel_backdrop.hlsl), compiled offline into a
# header that addon.cpp includes; every target that builds addon.cpp depends on mfgunlock_panel_shaders.
file(GLOB MFGUNLOCK_FXC_HINTS LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64")
list(SORT MFGUNLOCK_FXC_HINTS ORDER DESCENDING)
find_program(MFGUNLOCK_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" ${MFGUNLOCK_FXC_HINTS} REQUIRED)
set(MFGUNLOCK_PANEL_SHADERS "${CMAKE_CURRENT_BINARY_DIR}/panel_shaders")
add_custom_command(OUTPUT "${MFGUNLOCK_PANEL_SHADERS}/panel_backdrop_cs.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${MFGUNLOCK_PANEL_SHADERS}"
  COMMAND "${MFGUNLOCK_FXC}" /nologo /T cs_5_0 /E main /O3 /Vn g_panel_backdrop_cs
    /Fh "${MFGUNLOCK_PANEL_SHADERS}/panel_backdrop_cs.h" "${CMAKE_CURRENT_SOURCE_DIR}/../src/addons/mfgunlock/panel_backdrop.hlsl"
  DEPENDS ../src/addons/mfgunlock/panel_backdrop.hlsl VERBATIM)
add_custom_command(OUTPUT "${MFGUNLOCK_PANEL_SHADERS}/panel_compose_cs.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${MFGUNLOCK_PANEL_SHADERS}"
  COMMAND "${MFGUNLOCK_FXC}" /nologo /T cs_5_0 /E compose /O3 /Vn g_panel_compose_cs
    /Fh "${MFGUNLOCK_PANEL_SHADERS}/panel_compose_cs.h" "${CMAKE_CURRENT_SOURCE_DIR}/../src/addons/mfgunlock/panel_backdrop.hlsl"
  DEPENDS ../src/addons/mfgunlock/panel_backdrop.hlsl VERBATIM)
add_custom_target(mfgunlock_panel_shaders DEPENDS "${MFGUNLOCK_PANEL_SHADERS}/panel_backdrop_cs.h"
  "${MFGUNLOCK_PANEL_SHADERS}/panel_compose_cs.h")
add_library(mfgunlock_addon_compile OBJECT
  ../src/addons/mfgunlock/addon.cpp)
add_dependencies(mfgunlock_addon_compile mfgunlock_panel_shaders)
target_compile_definitions(mfgunlock_addon_compile PRIVATE
  WIN32 _WINDOWS $<$<NOT:$<CONFIG:Debug>>:NDEBUG> NOMINMAX mfgunlock_EXPORTS)
target_compile_options(mfgunlock_addon_compile PRIVATE /bigobj)
target_include_directories(mfgunlock_addon_compile SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/include"
  "${RENODX_SOURCE_DIR}/external/json/include"
  "${RENODX_SOURCE_DIR}/external/frozen/include"
  "${RENODX_SOURCE_DIR}/external/gtl/include"
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include"
  "${RENODX_SOURCE_DIR}/external/DLSS/include"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${MFGUNLOCK_PANEL_SHADERS}")
add_library(mfgunlock_1_4_2_control SHARED EXCLUDE_FROM_ALL
  ../src/addons/mfgunlock/addon.cpp)
target_compile_definitions(mfgunlock_1_4_2_control PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,COMPILE_DEFINITIONS>
  MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY)
target_compile_options(mfgunlock_1_4_2_control PRIVATE /bigobj)
target_include_directories(mfgunlock_1_4_2_control SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_1_4_2_control PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib"
  user32 gdi32 shell32 ole32 uuid comdlg32 advapi32 version)
get_target_property(MFGUNLOCK_NATIVE_LIBRARIES mfgunlock_1_4_2_control LINK_LIBRARIES)
set_target_properties(mfgunlock_1_4_2_control PROPERTIES
  PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock-1.4.2-control")
add_library(mfgunlock_local_low_overhead SHARED EXCLUDE_FROM_ALL
  ../src/addons/mfgunlock/addon.cpp)
target_compile_definitions(mfgunlock_local_low_overhead PRIVATE
  $<TARGET_PROPERTY:mfgunlock_1_4_2_control,COMPILE_DEFINITIONS>
  MFGUNLOCK_CONTINUOUS_BORDER_AXES MFGUNLOCK_RELEASE_1_4_3 MFGUNLOCK_RELEASE_1_4_4)
target_compile_options(mfgunlock_local_low_overhead PRIVATE /bigobj)
target_include_directories(mfgunlock_local_low_overhead SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_local_low_overhead PRIVATE
  ${MFGUNLOCK_NATIVE_LIBRARIES})
set_target_properties(mfgunlock_local_low_overhead PROPERTIES
  PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock")
add_library(mfgunlock_engineering_experimental SHARED EXCLUDE_FROM_ALL
  ../src/addons/mfgunlock/addon.cpp)
target_compile_definitions(mfgunlock_engineering_experimental PRIVATE
  $<TARGET_PROPERTY:mfgunlock_local_low_overhead,COMPILE_DEFINITIONS>
  MFGUNLOCK_ENGINEERING_EXPERIMENTAL)
target_compile_options(mfgunlock_engineering_experimental PRIVATE /bigobj)
target_include_directories(mfgunlock_engineering_experimental SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_engineering_experimental PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES})
set_target_properties(mfgunlock_engineering_experimental PROPERTIES
  PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock-engineering-exp")

# Publish the engineering build under its own release identity; retain the
# experimental lifecycle policy and the historical control targets.
add_library(mfgunlock_release_1_4_5 SHARED EXCLUDE_FROM_ALL
  ../src/addons/mfgunlock/addon.cpp)
target_compile_definitions(mfgunlock_release_1_4_5 PRIVATE
  $<TARGET_PROPERTY:mfgunlock_engineering_experimental,COMPILE_DEFINITIONS>
  MFGUNLOCK_RELEASE_1_4_5)
target_compile_options(mfgunlock_release_1_4_5 PRIVATE /bigobj)
target_include_directories(mfgunlock_release_1_4_5 SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_release_1_4_5 PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES})
set_target_properties(mfgunlock_release_1_4_5 PROPERTIES
  PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock-1.4.5")

if(MFGUNLOCK_BUILD_XEMFG)
  add_subdirectory(../src/addons/mfgunlock/xemfg xemfg)
endif()

add_executable(release_1_4_5_policy_tests quality_build_policy_tests.cpp)
target_compile_definitions(release_1_4_5_policy_tests PRIVATE
  $<TARGET_PROPERTY:mfgunlock_release_1_4_5,COMPILE_DEFINITIONS>)
target_include_directories(release_1_4_5_policy_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
add_test(NAME release_1_4_5_policy COMMAND release_1_4_5_policy_tests)

foreach(engineering_test IN ITEMS patch_transaction queue_ack provider_identity hook_failure stale_hook rehook loader_notify quality_numerical)
  add_executable(${engineering_test}_tests ${engineering_test}_tests.cpp)
  target_compile_definitions(${engineering_test}_tests PRIVATE NOMINMAX
    MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES
    MFGUNLOCK_RELEASE_1_4_3 MFGUNLOCK_RELEASE_1_4_4)
  target_include_directories(${engineering_test}_tests SYSTEM PRIVATE
    $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
  target_link_libraries(${engineering_test}_tests PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES})
  if(engineering_test STREQUAL "provider_identity")
    add_test(NAME ${engineering_test} COMMAND ${engineering_test}_tests ${ENGINEERING_OFFLINE_PROVIDERS})
    set_tests_properties(${engineering_test} PROPERTIES SKIP_RETURN_CODE 77)
  else()
    add_test(NAME ${engineering_test} COMMAND ${engineering_test}_tests)
  endif()
endforeach()
add_executable(engineering_kernel_emitter engineering_kernel_emitter.cpp)
target_compile_definitions(engineering_kernel_emitter PRIVATE
  $<TARGET_PROPERTY:mfgunlock_engineering_experimental,COMPILE_DEFINITIONS>)
add_executable(engineering_provider_probe provider_probe.cpp)
target_compile_definitions(engineering_provider_probe PRIVATE
  $<TARGET_PROPERTY:mfgunlock_engineering_experimental,COMPILE_DEFINITIONS>)
target_include_directories(engineering_provider_probe SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
add_test(NAME presentmon_semantics COMMAND powershell -NoProfile -ExecutionPolicy Bypass
  -File "${CMAKE_CURRENT_SOURCE_DIR}/presentmon_semantics_tests.ps1")
add_library(mfgunlock_border_axis_candidate SHARED EXCLUDE_FROM_ALL
  ../src/addons/mfgunlock/addon.cpp)
target_compile_definitions(mfgunlock_border_axis_candidate PRIVATE
  $<TARGET_PROPERTY:mfgunlock_1_4_2_control,COMPILE_DEFINITIONS>
  MFGUNLOCK_CONTINUOUS_BORDER_AXES)
target_compile_options(mfgunlock_border_axis_candidate PRIVATE /bigobj)
target_include_directories(mfgunlock_border_axis_candidate SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_border_axis_candidate PRIVATE
  ${MFGUNLOCK_NATIVE_LIBRARIES})
set_target_properties(mfgunlock_border_axis_candidate PROPERTIES
  PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock-border-axis-candidate")
add_executable(border_axis_tests border_axis_tests.cpp)
target_compile_definitions(border_axis_tests PRIVATE NOMINMAX)
add_test(NAME border_axis_tests COMMAND border_axis_tests)
add_executable(border_axis_warp_tests local_stability_warp_tests.cpp)
target_compile_definitions(border_axis_warp_tests PRIVATE NOMINMAX
  MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES)
add_test(NAME border_axis_warp_tests COMMAND border_axis_warp_tests)
add_executable(release_warp_tests local_stability_warp_tests.cpp)
target_compile_definitions(release_warp_tests PRIVATE NOMINMAX
  MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES MFGUNLOCK_RELEASE_1_4_3)
add_test(NAME release_warp_tests COMMAND release_warp_tests)
add_executable(stability_runtime_tests stability_runtime_tests.cpp)
target_compile_definitions(stability_runtime_tests PRIVATE NOMINMAX MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY)
target_compile_options(stability_runtime_tests PRIVATE /bigobj)
target_include_directories(stability_runtime_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(stability_runtime_tests PRIVATE
  ${MFGUNLOCK_NATIVE_LIBRARIES})
add_test(NAME stability_runtime_tests COMMAND stability_runtime_tests)
add_executable(local_stability_warp_tests local_stability_warp_tests.cpp)
target_compile_definitions(local_stability_warp_tests PRIVATE NOMINMAX MFGUNLOCK_LOCAL_STABILITY)
add_test(NAME local_stability_warp_tests COMMAND local_stability_warp_tests)
add_executable(release_isolation_tests release_isolation_tests.cpp)
target_compile_definitions(release_isolation_tests PRIVATE RELEASE_SOURCE_ROOT="${CMAKE_CURRENT_SOURCE_DIR}/..")
add_test(NAME release_isolation_tests COMMAND release_isolation_tests)
foreach(policy_variant IN ITEMS local_low_overhead research_baseline border_axis_policy release_policy)
  add_executable(${policy_variant}_tests quality_build_policy_tests.cpp)
  target_compile_definitions(${policy_variant}_tests PRIVATE NOMINMAX)
  target_include_directories(${policy_variant}_tests SYSTEM PRIVATE
    "${RENODX_SOURCE_DIR}/external/reshade")
  add_test(NAME ${policy_variant}_tests COMMAND ${policy_variant}_tests)
endforeach()
target_compile_definitions(local_low_overhead_tests PRIVATE MFGUNLOCK_LOCAL_LOW_OVERHEAD)
target_compile_definitions(border_axis_policy_tests PRIVATE MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES)
target_compile_definitions(release_policy_tests PRIVATE MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES MFGUNLOCK_RELEASE_1_4_3)
add_executable(latency_analysis_tests latency_analysis_tests.cpp)
target_compile_definitions(latency_analysis_tests PRIVATE NOMINMAX)
add_test(NAME latency_analysis_tests COMMAND latency_analysis_tests)
add_executable(runtime_hook_tests runtime_hook_tests.cpp)
target_compile_definitions(runtime_hook_tests PRIVATE NOMINMAX)
target_include_directories(runtime_hook_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/Detours/include")
target_link_libraries(runtime_hook_tests PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib")
add_test(NAME runtime_hook_tests COMMAND runtime_hook_tests)
add_executable(latency_reflex_tests latency_reflex_tests.cpp)
target_compile_definitions(latency_reflex_tests PRIVATE NOMINMAX)
target_include_directories(latency_reflex_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/Detours/include")
target_link_libraries(latency_reflex_tests PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib")
add_test(NAME latency_reflex_tests COMMAND latency_reflex_tests)
add_executable(mfgdiagnostics_tests diagnostics_tests.cpp)
target_compile_definitions(mfgdiagnostics_tests PRIVATE NOMINMAX)
target_compile_options(mfgdiagnostics_tests PRIVATE /bigobj)
target_include_directories(mfgdiagnostics_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/json/include"
  "${RENODX_SOURCE_DIR}/external/Detours/include")
target_link_libraries(mfgdiagnostics_tests PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib")
add_test(NAME mfgdiagnostics_tests COMMAND mfgdiagnostics_tests)
add_executable(hdr_compat_tests hdr_compat_tests.cpp)
target_compile_definitions(hdr_compat_tests PRIVATE NOMINMAX)
target_include_directories(hdr_compat_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME hdr_compat_tests COMMAND hdr_compat_tests)
add_executable(quality_guard_tests quality_guard_tests.cpp)
target_compile_definitions(quality_guard_tests PRIVATE NOMINMAX)
target_include_directories(quality_guard_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME quality_guard_tests COMMAND quality_guard_tests)
add_executable(input_diagnostics_tests input_diagnostics_tests.cpp)
target_compile_definitions(input_diagnostics_tests PRIVATE NOMINMAX)
target_include_directories(input_diagnostics_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME input_diagnostics_tests COMMAND input_diagnostics_tests)
add_executable(pacing_policy_tests pacing_policy_tests.cpp)
add_test(NAME pacing_policy_tests COMMAND pacing_policy_tests)
add_executable(reflex_pacing_tests reflex_pacing_tests.cpp)
target_compile_definitions(reflex_pacing_tests PRIVATE NOMINMAX)
target_include_directories(reflex_pacing_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME reflex_pacing_tests COMMAND reflex_pacing_tests)
add_executable(memory_policy_tests memory_policy_tests.cpp)
target_include_directories(memory_policy_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME memory_policy_tests COMMAND memory_policy_tests)
add_executable(force_policy_tests force_policy_tests.cpp)
target_include_directories(force_policy_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME force_policy_tests COMMAND force_policy_tests)
add_executable(dlss_preset_tests dlss_preset_tests.cpp)
target_include_directories(dlss_preset_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME dlss_preset_tests COMMAND dlss_preset_tests)
# 1.8.7: the vendored nefh RTX 20/30 provider preparation, on real providers.
set(AMPERE_OFFLINE_PROVIDERS "" CACHE STRING "DLSS-G providers for the RTX 20/30 preparation test")
add_executable(ampere_prepare_tests ampere_prepare_tests.cpp)
target_compile_definitions(ampere_prepare_tests PRIVATE NOMINMAX)
target_include_directories(ampere_prepare_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
add_test(NAME ampere_prepare COMMAND ampere_prepare_tests ${AMPERE_OFFLINE_PROVIDERS})
add_executable(preada_gate_tests preada_gate_tests.cpp)
target_compile_definitions(preada_gate_tests PRIVATE NOMINMAX)
target_include_directories(preada_gate_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
add_test(NAME preada_gate COMMAND preada_gate_tests ${AMPERE_OFFLINE_PROVIDERS})
set_tests_properties(preada_gate PROPERTIES SKIP_RETURN_CODE 77)
set_tests_properties(ampere_prepare PROPERTIES SKIP_RETURN_CODE 77)
add_executable(generic_gate_tests generic_gate_tests.cpp)
add_test(NAME generic_gate_tests COMMAND generic_gate_tests)
add_executable(gpu_arch_tests gpu_arch_tests.cpp)
target_link_libraries(gpu_arch_tests PRIVATE advapi32)
add_test(NAME gpu_arch_tests COMMAND gpu_arch_tests)
# 1.10.0 (plan 2.1): the caller rule of the RTX 20/30 architecture answer.
add_executable(preada_caller_tests preada_caller_tests.cpp)
target_compile_definitions(preada_caller_tests PRIVATE NOMINMAX
  MFGUNLOCK_LOCAL_LOW_OVERHEAD MFGUNLOCK_LOCAL_STABILITY MFGUNLOCK_CONTINUOUS_BORDER_AXES
  MFGUNLOCK_RELEASE_1_4_3 MFGUNLOCK_RELEASE_1_4_4)
target_compile_options(preada_caller_tests PRIVATE /bigobj)
target_include_directories(preada_caller_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(preada_caller_tests PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES})
add_test(NAME preada_caller COMMAND preada_caller_tests)
add_executable(fg_chain_tests fg_chain_tests.cpp)
add_test(NAME fg_chain_tests COMMAND fg_chain_tests)
add_executable(drs_report_tests drs_report_tests.cpp)
target_compile_definitions(drs_report_tests PRIVATE NOMINMAX)
target_include_directories(drs_report_tests SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
add_test(NAME drs_report_tests COMMAND drs_report_tests)
set_tests_properties(drs_report_tests PROPERTIES SKIP_RETURN_CODE 77)
# 1.9.0: nefh's own unit tests for the vendored provider preparation (MIT,
# MFGAmpereUnlock-RenoDx contrib/validation), namespace adjusted. Asserts stay
# on in Release: they are the oracle.
foreach(nefh_test ptx_retarget_test cubin_trial_test)
  add_executable(ampere_${nefh_test} ampere/${nefh_test}.cpp)
  target_compile_definitions(ampere_${nefh_test} PRIVATE NOMINMAX)
  target_compile_options(ampere_${nefh_test} PRIVATE /UNDEBUG)
  target_include_directories(ampere_${nefh_test} SYSTEM PRIVATE
    $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
  add_test(NAME ampere_${nefh_test} COMMAND ampere_${nefh_test})
  set_tests_properties(ampere_${nefh_test} PROPERTIES TIMEOUT 120)
endforeach()
add_executable(ngx_param_vtable_tests ngx_param_vtable_tests.cpp)
add_test(NAME ngx_param_vtable_tests COMMAND ngx_param_vtable_tests)
add_executable(module_scan_tests module_scan_tests.cpp)
add_test(NAME module_scan_tests COMMAND module_scan_tests)
# Plan 5.3: what the loader notification guarantees for the DLSS-G trigger.
add_library(loader_notification_probe_dll SHARED loader_notification_probe_dll.cpp)
add_executable(loader_notification_probe loader_notification_probe.cpp)
add_test(NAME loader_notification_probe COMMAND loader_notification_probe $<TARGET_FILE:loader_notification_probe_dll>)
add_executable(runtime_version_tests runtime_version_tests.cpp)
add_test(NAME runtime_version_tests COMMAND runtime_version_tests)
add_executable(validation_status_tests validation_status_tests.cpp)
add_test(NAME validation_status_tests COMMAND validation_status_tests)
add_executable(provider_probe provider_probe.cpp)
target_compile_definitions(provider_probe PRIVATE NOMINMAX)
target_include_directories(provider_probe SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/reshade")
add_executable(blackwell_kernel_tests blackwell_kernel_tests.cpp)
target_compile_definitions(blackwell_kernel_tests PRIVATE MFGUNLOCK_LOCAL_STABILITY)
target_compile_definitions(blackwell_kernel_tests PRIVATE NOMINMAX)
target_include_directories(blackwell_kernel_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/reshade")
add_test(NAME blackwell_kernel_tests COMMAND blackwell_kernel_tests)
add_executable(thin_geometry_tests thin_geometry_tests.cpp)
target_compile_definitions(thin_geometry_tests PRIVATE NOMINMAX)
add_test(NAME thin_geometry_tests COMMAND thin_geometry_tests)
# 1.7 (plan C.3): needs a local 310.9.16 provider; skipped without one.
set(THIN_GEOMETRY_PROVIDER "${CMAKE_SOURCE_DIR}/../../../runtime-310.9.16/vendor/nvngx_dlssg.dll"
  CACHE FILEPATH "Local 310.9.16 nvngx_dlssg.dll for thin_geometry_provider_tests")
add_executable(thin_geometry_provider_tests thin_geometry_provider_tests.cpp)
target_compile_definitions(thin_geometry_provider_tests PRIVATE NOMINMAX)
add_test(NAME thin_geometry_provider_tests COMMAND thin_geometry_provider_tests "${THIN_GEOMETRY_PROVIDER}")
set_tests_properties(thin_geometry_provider_tests PROPERTIES SKIP_RETURN_CODE 77)
add_executable(adaptive_quality_v2_tests adaptive_quality_v2_tests.cpp)
add_test(NAME adaptive_quality_v2_tests COMMAND adaptive_quality_v2_tests)
add_executable(adaptive_inpaint_v3_tests adaptive_inpaint_v3_tests.cpp)
add_test(NAME adaptive_inpaint_v3_tests COMMAND adaptive_inpaint_v3_tests)
add_executable(cuda_temporal_tests cuda_temporal_tests.cpp)
target_compile_definitions(cuda_temporal_tests PRIVATE
  NOMINMAX MFGUNLOCK_CUDA_TEMPORAL_TESTING)
target_include_directories(cuda_temporal_tests SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/Detours/include")
target_link_libraries(cuda_temporal_tests PRIVATE
  "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib")
add_test(NAME cuda_temporal_tests COMMAND cuda_temporal_tests)
find_program(POWERSHELL_EXECUTABLE NAMES powershell)
if(POWERSHELL_EXECUTABLE)
  add_test(NAME capture_comparison COMMAND "${POWERSHELL_EXECUTABLE}" -NoProfile
    -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/compare_tests.ps1")
endif()
find_package(Python3 COMPONENTS Interpreter REQUIRED)
if(Python3_Interpreter_FOUND)
  add_test(NAME research_workflow COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/research_workflow_tests.py")
  add_test(NAME ini_panel_parity COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/ini_panel_parity_tests.py")
  add_test(NAME frame_warp_shaders COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/frame_warp_shader_tests.py")
  # 1.10.0 (plan 5): no panel text outside the language tables; tables in step.
  # 1.10.0 (plan XMX/Vulkan/VRAM): the D3D12 XMX files are guarded.
  add_test(NAME xmx_dx12_guard COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/xmx_dx12_guard_tests.py")
  add_test(NAME panel_strings COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/extract_panel_strings.py" --check)
  add_test(NAME panel_tables COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/sync_panel_tables.py" --check)
  add_test(NAME xemfg_replay_corpus COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/xemfg_replay_tests.py")
  add_test(NAME quality_refinement
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/quality_refinement_tests.py")
  add_test(NAME silhouette_guard
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/silhouette_guard_tests.py")
endif()

# Keep candidate and control identities reviewable; no NVIDIA payload is exported.
if(Python3_Interpreter_FOUND)
  foreach(variant IN ITEMS control border-axis-candidate release-1.4.4)
    if(variant STREQUAL "control")
      set(addon_target mfgunlock_1_4_2_control)
    elseif(variant STREQUAL "release-1.4.4")
      set(addon_target mfgunlock_local_low_overhead)
    else()
      set(addon_target mfgunlock_border_axis_candidate)
    endif()
    add_custom_command(TARGET ${addon_target} POST_BUILD
      COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools/write_build_manifest.py"
        --addon "$<TARGET_FILE:${addon_target}>" --source-root "${CMAKE_CURRENT_SOURCE_DIR}/.."
        --variant "${variant}"
      VERBATIM)
  endforeach()
endif()

set_property(TARGET mfgunlock_1_4_2_control mfgunlock_local_low_overhead mfgunlock_border_axis_candidate APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../tools/write_build_manifest.py")

if(Python3_Interpreter_FOUND)
  add_test(NAME engineering_manifest COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/engineering_manifest_tests.py"
    "$<TARGET_FILE:mfgunlock_engineering_experimental>"
    "${CMAKE_CURRENT_BINARY_DIR}/mfgunlock_engineering_experimental.vcxproj")
  set_tests_properties(engineering_manifest PROPERTIES SKIP_RETURN_CODE 77)
  add_test(NAME release_1_4_5_manifest COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/engineering_manifest_tests.py"
    "$<TARGET_FILE:mfgunlock_release_1_4_5>"
    "${CMAKE_CURRENT_BINARY_DIR}/mfgunlock_release_1_4_5.vcxproj"
    "release-1.4.5")
  set_tests_properties(release_1_4_5_manifest PROPERTIES SKIP_RETURN_CODE 77)
endif()

# 1.11.0 (H1): the HUD fix's full-screen pass rule.
add_executable(hud_pass_tests hud_pass_tests.cpp)
add_test(NAME hud_pass COMMAND hud_pass_tests)

# 1.11.0 (plan items B1 and B2): test labels.
#   pure: no GPU, no game, no window and no file from the development PC. CI runs
#         `ctest -L pure`, so a new pure test joins CI by being listed here.
#   Every other test holds the "display" resource lock: they open windows, take the
#   focus, go exclusive fullscreen or use the GPU, and run one at a time even under
#   `ctest -j`, while pure tests run beside them.
set(MFGUNLOCK_PURE_TESTS
  config_atomic_save latency_marker_admission xmx_policy streamline_log i18n fg_chain_tests
  ngx_param_vtable_tests preada_caller generic_gate_tests runtime_version_tests pacing_policy_tests
  reflex_pacing_tests drs_report_tests dlss_preset_tests force_policy_tests memory_policy_tests
  validation_status_tests panel_strings panel_tables ini_panel_parity release_isolation_tests
  # 1.11.0: not in CI's old list; none needs a GPU, a game or a local file.
  gpu_arch_tests crash_record module_scan_tests hdr_compat_tests latency_analysis_tests
  mfgdiagnostics_tests input_diagnostics_tests quality_guard_tests force_fg support_files
  vram_timeline xemfg_compatibility_policy latency_reflex_tests ngx_requirements
  queue_ack patch_transaction hook_failure stale_hook rehook hud_pass perf_stats hang_watch
  # Built only with MFGUNLOCK_BUILD_XEMFG (not in CI).
  xemfg_vulkan_policy xemfg_vulkan_queue)
set(_mfg_test_dirs "${CMAKE_CURRENT_SOURCE_DIR}")
if(MFGUNLOCK_BUILD_XEMFG)
  list(APPEND _mfg_test_dirs "${CMAKE_CURRENT_SOURCE_DIR}/../src/addons/mfgunlock/xemfg")
endif()
set(_mfg_labelled "")
foreach(_dir IN LISTS _mfg_test_dirs)
  get_property(_tests DIRECTORY "${_dir}" PROPERTY TESTS)
  foreach(_test IN LISTS _tests)
    if(_test IN_LIST MFGUNLOCK_PURE_TESTS)
      set_property(TEST "${_test}" DIRECTORY "${_dir}" APPEND PROPERTY LABELS pure)
      list(APPEND _mfg_labelled "${_test}")
    else()
      set_property(TEST "${_test}" DIRECTORY "${_dir}" APPEND PROPERTY RESOURCE_LOCK display)
    endif()
  endforeach()
endforeach()
foreach(_test IN LISTS MFGUNLOCK_PURE_TESTS)
  if(NOT _test IN_LIST _mfg_labelled AND NOT _test MATCHES "^xemfg_vulkan_")
    message(WARNING "MFGUNLOCK_PURE_TESTS names ${_test}, which this configuration does not define")
  endif()
endforeach()
