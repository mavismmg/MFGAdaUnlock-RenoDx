enable_language(C)
enable_language(RC)
set(XEMFG_SDK_ROOT "" CACHE PATH "Intel XeSS SDK headers")
set(XEMFG_INPUTS "${CMAKE_SOURCE_DIR}/../build/xemfg-inputs" CACHE PATH "Verified, local XeMFG data resources")
set(XEMFG_GENERATED "${CMAKE_SOURCE_DIR}/../build/xemfg-generated" CACHE PATH "Verified program resource table")
if(NOT EXISTS "${XEMFG_SDK_ROOT}/inc/xess_fg/xefg_swapchain_d3d12.h")
  message(FATAL_ERROR "Set XEMFG_SDK_ROOT to the Intel SDK checkout")
endif()
foreach(required IN ITEMS embedded_xess_programs.generated.h embedded_xess_programs.rc)
  if(NOT EXISTS "${XEMFG_GENERATED}/${required}")
    message(FATAL_ERROR "Run prepare_xemfg_inputs.py and vendor/generate_xess_programs.py first")
  endif()
endforeach()
configure_file(notices.rc.in "${CMAKE_CURRENT_BINARY_DIR}/notices.rc" @ONLY)
configure_file(native_notices.rc.in "${CMAKE_CURRENT_BINARY_DIR}/native_notices.rc" @ONLY)
add_test(NAME xemfg_version_resource COMMAND "${CMAKE_COMMAND}" -DRC=${CMAKE_CURRENT_SOURCE_DIR}/native_notices.rc.in
  -P "${CMAKE_SOURCE_DIR}/version_resource_check.cmake")
set(XEMFG_MODEL_SOURCES backend.cpp
  vendor/host_unlock.cpp vendor/runtime_payload.cpp vendor/sdk_pacing.cpp native_xvk_stub.cpp vendor/cuda/cuda_route.cpp
  vendor/third_party/minhook/src/buffer.c vendor/third_party/minhook/src/hook.c
  vendor/third_party/minhook/src/trampoline.c vendor/third_party/minhook/src/hde/hde64.c
  "${XEMFG_GENERATED}/embedded_xess_programs.rc"
  "${XEMFG_INPUTS}/embedded_xess_shaders.rc"
  "${XEMFG_INPUTS}/embedded_xefg_cuda.rc")
add_library(mfgunlock_xemfg SHARED ${XEMFG_MODEL_SOURCES} "${CMAKE_CURRENT_BINARY_DIR}/notices.rc")
target_compile_definitions(mfgunlock_xemfg PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)
target_compile_options(mfgunlock_xemfg PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/bigobj> /utf-8)
target_compile_options(mfgunlock_xemfg PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/Zi>)
target_link_options(mfgunlock_xemfg PRIVATE /DEBUG:FULL $<$<NOT:$<CONFIG:Debug>>:/OPT:REF> $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>)
target_include_directories(mfgunlock_xemfg PRIVATE vendor
  "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${XEMFG_INPUTS}" "${XEMFG_GENERATED}")
target_link_libraries(mfgunlock_xemfg PRIVATE d3d12 dxgi bcrypt version psapi user32)
set_target_properties(mfgunlock_xemfg PROPERTIES PREFIX "" SUFFIX ".asi" OUTPUT_NAME "MFGAdaUnlock.XeMFG"
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# 1.12.2 (item 4): the floating panel's Direct2D + DirectWrite renderer (dwui/dwui.cmake).
include("${CMAKE_CURRENT_SOURCE_DIR}/../dwui/dwui.cmake")

add_library(mfgunlock_dual_backend SHARED ../addon.cpp)
add_dependencies(mfgunlock_dual_backend mfgunlock_panel_shaders)
mfgunlock_add_dwui(mfgunlock_dual_backend)
target_compile_definitions(mfgunlock_dual_backend PRIVATE
  $<TARGET_PROPERTY:mfgunlock_release_1_4_5,COMPILE_DEFINITIONS> MFGUNLOCK_DUAL_BACKEND)
target_compile_options(mfgunlock_dual_backend PRIVATE /bigobj /utf-8)
target_include_directories(mfgunlock_dual_backend SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_dual_backend PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES})
set_target_properties(mfgunlock_dual_backend PROPERTIES PREFIX "" SUFFIX ".addon64" OUTPUT_NAME "renodx-mfgunlock-dual"
  MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Plan 4.2: the motion-vector dejitter pass, compiled offline into a header.
file(GLOB XEMFG_FXC_HINTS LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64")
list(SORT XEMFG_FXC_HINTS ORDER DESCENDING)
find_program(XEMFG_FXC fxc HINTS "$ENV{WindowsSdkVerBinPath}x64" ${XEMFG_FXC_HINTS} REQUIRED)
set(XEMFG_SHADER_HEADERS "${CMAKE_CURRENT_BINARY_DIR}/shaders")
add_custom_command(OUTPUT "${XEMFG_SHADER_HEADERS}/native_dejitter_cs.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${XEMFG_SHADER_HEADERS}"
  COMMAND "${XEMFG_FXC}" /nologo /T cs_5_0 /E main /O3 /Vn g_native_dejitter_cs
    /Fh "${XEMFG_SHADER_HEADERS}/native_dejitter_cs.h" "${CMAKE_CURRENT_SOURCE_DIR}/native_dejitter.hlsl"
  DEPENDS native_dejitter.hlsl VERBATIM)
# 1.7 (plan E.2): the HUD stabilization mask.
add_custom_command(OUTPUT "${XEMFG_SHADER_HEADERS}/native_ui_mask_cs.h"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${XEMFG_SHADER_HEADERS}"
  COMMAND "${XEMFG_FXC}" /nologo /T cs_5_0 /E main /O3 /Vn g_native_ui_mask_cs
    /Fh "${XEMFG_SHADER_HEADERS}/native_ui_mask_cs.h" "${CMAKE_CURRENT_SOURCE_DIR}/native_ui_mask.hlsl"
  DEPENDS native_ui_mask.hlsl VERBATIM)
# Plan 4.4: scRGB to HDR10 encoder (fullscreen triangle).
foreach(stage IN ITEMS vs ps)
  string(TOUPPER "${stage}" XEMFG_STAGE)
  set(XEMFG_ENTRY FullscreenVS)
  if(stage STREQUAL "ps")
    set(XEMFG_ENTRY EncodePS)
  endif()
  add_custom_command(OUTPUT "${XEMFG_SHADER_HEADERS}/native_scrgb_${stage}.h"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${XEMFG_SHADER_HEADERS}"
    COMMAND "${XEMFG_FXC}" /nologo /T ${stage}_5_0 /E ${XEMFG_ENTRY} /O3 /Vn g_native_scrgb_${stage}
      /Fh "${XEMFG_SHADER_HEADERS}/native_scrgb_${stage}.h" "${CMAKE_CURRENT_SOURCE_DIR}/native_scrgb.hlsl"
    DEPENDS native_scrgb.hlsl VERBATIM)
endforeach()
set(XEMFG_GPU_PASS_SOURCES native_dejitter.cpp native_hud_copy.cpp "${XEMFG_SHADER_HEADERS}/native_dejitter_cs.h"
  native_ui_mask.cpp "${XEMFG_SHADER_HEADERS}/native_ui_mask_cs.h"
  native_scrgb.cpp "${XEMFG_SHADER_HEADERS}/native_scrgb_vs.h" "${XEMFG_SHADER_HEADERS}/native_scrgb_ps.h")

# 2.0.0: DLSS and frame generation in games without DLSS.
set(XEMFG_VULKAN_HEADERS "${CMAKE_SOURCE_DIR}/../../../deps/vulkan-headers/include" CACHE PATH
  "Khronos Vulkan-Headers include directory (1.3 or later)")
set(XEMFG_XVK_PROGRAMS "${CMAKE_SOURCE_DIR}/../../../deps/xvk-programs" CACHE PATH
  "Folder written by tools/extract_xvk_programs.py")
add_subdirectory(../scene_feed scene_feed)
add_library(mfgunlock_native_xemfg SHARED ../addon.cpp ${XEMFG_MODEL_SOURCES}
  ${XEMFG_GPU_PASS_SOURCES}
  native_bridge.cpp native_factory.cpp native_continuity.cpp native_reframework.cpp native_streamline.cpp native_frame_packet.cpp native_ffx.cpp native_synthetic.cpp native_scene_feed.cpp native_ngx.cpp native_swapchain.cpp native_latency.cpp native_ui.cpp native_diagnostics.cpp native_session.cpp native_profiles.cpp native_compatibility.cpp native_trace.cpp native_overlay.cpp native_panel.cpp native_controls.cpp native_window.cpp dependency_manager.cpp "${CMAKE_CURRENT_BINARY_DIR}/native_notices.rc")
add_dependencies(mfgunlock_native_xemfg mfgunlock_panel_shaders)
target_compile_definitions(mfgunlock_native_xemfg PRIVATE
  $<TARGET_PROPERTY:mfgunlock_release_1_4_5,COMPILE_DEFINITIONS>
  MFGUNLOCK_DUAL_BACKEND MFGUNLOCK_NATIVE_XEMFG UNICODE _UNICODE)
# 2.0.0: a tester build names itself in the log, the panel and the report. Empty for a release
# (tools/Prepare-Release.ps1 refuses one with a label).
set(MFGUNLOCK_BUILD_LABEL "" CACHE STRING "Test build label, for example 2.0.0-test2; empty for a release")
if(MFGUNLOCK_BUILD_LABEL)
  target_compile_definitions(mfgunlock_native_xemfg PRIVATE "MFGUNLOCK_BUILD_LABEL=\"${MFGUNLOCK_BUILD_LABEL}\"")
endif()
target_compile_options(mfgunlock_native_xemfg PRIVATE /bigobj /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/Zi>)
target_include_directories(mfgunlock_native_xemfg PRIVATE vendor
  "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include"
  "${XEMFG_SHADER_HEADERS}"
  "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${XEMFG_INPUTS}" "${XEMFG_GENERATED}"
  "${RENODX_SOURCE_DIR}/external/reshade/include")
target_include_directories(mfgunlock_native_xemfg SYSTEM PRIVATE
  $<TARGET_PROPERTY:mfgunlock_addon_compile,INCLUDE_DIRECTORIES>)
target_link_libraries(mfgunlock_native_xemfg PRIVATE ${MFGUNLOCK_NATIVE_LIBRARIES} mfgunlock_scene_feed d3d12 dxgi bcrypt psapi delayimp)
mfgunlock_add_dwui(mfgunlock_native_xemfg)
# 1.5.2: the DLLs only XeMFG calls load on first use. The DLSS-G backend then
# maps the same imports as 1.4.5 (KERNEL32, USER32, VERSION), also when ReShade
# loads the addon from its own DllMain (ADDON.LoadFromDllMain).
set(XEMFG_DELAY_LOADED d3d12.dll dxgi.dll bcrypt.dll SHELL32.dll)
list(TRANSFORM XEMFG_DELAY_LOADED PREPEND "/DELAYLOAD:" OUTPUT_VARIABLE XEMFG_DELAY_OPTIONS)
target_link_options(mfgunlock_native_xemfg PRIVATE /DEBUG:FULL $<$<NOT:$<CONFIG:Debug>>:/OPT:REF> $<$<NOT:$<CONFIG:Debug>>:/OPT:ICF>
  ${XEMFG_DELAY_OPTIONS})
set_target_properties(mfgunlock_native_xemfg PROPERTIES PREFIX "" SUFFIX ".addon64"
  OUTPUT_NAME "renodx-mfgunlock-native" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
  add_test(NAME xemfg_addon_imports COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_import_tests.py"
    $<TARGET_FILE:mfgunlock_native_xemfg>)
endif()

# Explicit offline probe only. Never built by ALL, packaged, or installed in a
# game: it records initialization parameter/weight identities for shader audits.
add_library(mfgunlock_native_xemfg_init_probe SHARED EXCLUDE_FROM_ALL
  $<TARGET_PROPERTY:mfgunlock_native_xemfg,SOURCES>)
foreach(prop IN ITEMS COMPILE_DEFINITIONS COMPILE_OPTIONS INCLUDE_DIRECTORIES LINK_LIBRARIES LINK_OPTIONS)
  set_property(TARGET mfgunlock_native_xemfg_init_probe PROPERTY ${prop} $<TARGET_PROPERTY:mfgunlock_native_xemfg,${prop}>)
endforeach()
target_compile_definitions(mfgunlock_native_xemfg_init_probe PRIVATE XESS_INIT_PROBE)
set_target_properties(mfgunlock_native_xemfg_init_probe PROPERTIES PREFIX "" SUFFIX ".addon64"
  OUTPUT_NAME "renodx-mfgunlock-init-probe" MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(xemfg_streamline_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_streamline_fixture.cpp")
target_compile_definitions(xemfg_streamline_fixture PRIVATE SL_INTERPOSER)
target_include_directories(xemfg_streamline_fixture PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/include")
target_link_options(xemfg_streamline_fixture PRIVATE /OPT:NOICF)
set_target_properties(xemfg_streamline_fixture PROPERTIES OUTPUT_NAME "sl.interposer")
add_library(xemfg_ngx_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_ngx_fixture.cpp")
target_link_options(xemfg_ngx_fixture PRIVATE /OPT:NOICF)
set_target_properties(xemfg_ngx_fixture PROPERTIES OUTPUT_NAME "_nvngx")
add_executable(xemfg_ngx_smoke "${CMAKE_SOURCE_DIR}/xemfg_ngx_smoke.cpp")
target_compile_definitions(xemfg_ngx_smoke PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_ngx_smoke PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_link_libraries(xemfg_ngx_smoke PRIVATE d3d12 dxgi user32)
add_library(xemfg_ffx_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_ffx_fixture.cpp")
# Identical entry bodies must keep distinct addresses, as in a real loader.
target_link_options(xemfg_ffx_fixture PRIVATE /OPT:NOICF)
set_target_properties(xemfg_ffx_fixture PROPERTIES OUTPUT_NAME "amd_fidelityfx_loader_dx12")
add_library(xemfg_sl1_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_sl1_fixture.cpp")
target_link_options(xemfg_sl1_fixture PRIVATE /OPT:NOICF)
set_target_properties(xemfg_sl1_fixture PROPERTIES OUTPUT_NAME "sl1.interposer")
add_library(xemfg_observer_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_observer_fixture.cpp")
target_include_directories(xemfg_observer_fixture PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/include")
target_compile_definitions(xemfg_observer_fixture PRIVATE NOMINMAX)
set_target_properties(xemfg_observer_fixture PROPERTIES OUTPUT_NAME "gameoverlayrenderer64")
add_executable(xemfg_native_smoke "${CMAKE_SOURCE_DIR}/xemfg_native_smoke.cpp")
target_compile_definitions(xemfg_native_smoke PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_native_smoke PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/include" "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/reshade/include")
target_link_libraries(xemfg_native_smoke PRIVATE d3d12 dxgi dxguid user32 dbghelp)
# Plan 6.1: the DLSS-G backend against the Streamline fixture.
add_executable(dlssg_streamline_smoke "${CMAKE_SOURCE_DIR}/dlssg_streamline_smoke.cpp")
target_compile_definitions(dlssg_streamline_smoke PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(dlssg_streamline_smoke PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_link_libraries(dlssg_streamline_smoke PRIVATE d3d12 dxgi)
# 1.10.0 (plan "DLSS-G em jogos só com DLSS", step 0): a game calling DLSS SR straight through NGX.
add_executable(ngx_sr_app "${CMAKE_SOURCE_DIR}/ngx_sr_app.cpp")
target_compile_definitions(ngx_sr_app PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(ngx_sr_app PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include"
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
target_link_libraries(ngx_sr_app PRIVATE d3d12 dxgi dxguid d3dcompiler user32 advapi32)
# 2.0.0: a game with no upscaler, in DirectX 11 or 12 (scene_feed/).
add_executable(scene_app "${CMAKE_SOURCE_DIR}/scene_app.cpp")
target_compile_definitions(scene_app PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(scene_app PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_link_libraries(scene_app PRIVATE d3d11 d3d12 dxgi dxguid d3dcompiler user32 advapi32)
# 2.0.0: a mod that hooks MFG Unlock's sl.dlss_g.dll and waits for the game, as REFramework does.
add_library(stuck_mod SHARED "${CMAKE_SOURCE_DIR}/stuck_mod.cpp")
target_compile_definitions(stuck_mod PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(stuck_mod PRIVATE "${RENODX_SOURCE_DIR}/external/Detours/include")
target_link_libraries(stuck_mod PRIVATE "${RENODX_SOURCE_DIR}/external/Detours/lib.X64/detours.lib")
# 1.12.0 plan (DLSS 5, N0.1): the NGX feature ids the driver's NGX core answers for (a research tool, no test).
add_executable(ngx_feature_probe "${CMAKE_SOURCE_DIR}/ngx_feature_probe.cpp")
target_compile_definitions(ngx_feature_probe PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(ngx_feature_probe PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_link_libraries(ngx_feature_probe PRIVATE d3d12 dxgi advapi32)
# 1.12.0 (DLSS 5): neural rendering on an image outside any game, and the module the calls go through.
add_library(mfgunlock_nvngx SHARED "${CMAKE_SOURCE_DIR}/nr_shim.cpp")
set_target_properties(mfgunlock_nvngx PROPERTIES OUTPUT_NAME "mfgunlock_nvngx")
target_compile_options(mfgunlock_nvngx PRIVATE /Ob0)
add_executable(nr_probe "${CMAKE_SOURCE_DIR}/nr_probe.cpp")
target_compile_definitions(nr_probe PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(nr_probe PRIVATE "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
target_compile_features(nr_probe PRIVATE cxx_std_20)
target_link_libraries(nr_probe PRIVATE d3d12 dxgi advapi32 ole32 windowscodecs wintrust crypt32 version)
add_dependencies(nr_probe mfgunlock_nvngx)
# 1.12.0 (DLSS 5): the shim travels inside the add-on (resource MFGUNLOCK_NR_SHIM), written out on first use,
# so a game needs only nvngx_dlssnr.dll beside its exe.
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/nr_shim_embed_$<CONFIG>.rc"
  CONTENT "MFGUNLOCK_NR_SHIM RCDATA \"$<TARGET_FILE:mfgunlock_nvngx>\"
")
target_sources(mfgunlock_native_xemfg PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/nr_shim_embed_$<CONFIG>.rc")
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/nr_shim_embed_$<CONFIG>.rc" PROPERTIES
  OBJECT_DEPENDS "$<TARGET_FILE:mfgunlock_nvngx>" GENERATED TRUE)
add_dependencies(mfgunlock_native_xemfg mfgunlock_nvngx)
# 1.12.0 (DLSS 5, phase E): neural rendering's Vulkan passes, HLSL to SPIR-V with dxc at build time.
find_program(XEMFG_DXC dxc HINTS "${CMAKE_SOURCE_DIR}/../../../sl-samples/sample-v2.11.1/_build/_deps/dxc-src/bin/x64"
  "$ENV{WindowsSdkVerBinPath}x64")
if(XEMFG_DXC)
  set(NR_VK_HLSL "${CMAKE_CURRENT_SOURCE_DIR}/../nr_vulkan.hlsl")
  set(NR_VK_OUT "${CMAKE_CURRENT_BINARY_DIR}/nr_vk")
  add_custom_command(OUTPUT "${NR_VK_OUT}/nr_vulkan_spv.h"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${NR_VK_OUT}"
    COMMAND "${XEMFG_DXC}" -spirv -T cs_6_0 -E reduce_vk -fspv-target-env=vulkan1.1 -Fo "${NR_VK_OUT}/reduce_vk.spv" "${NR_VK_HLSL}"
    COMMAND "${XEMFG_DXC}" -spirv -T cs_6_0 -E compose_vk -fspv-target-env=vulkan1.1 -Fo "${NR_VK_OUT}/compose_vk.spv" "${NR_VK_HLSL}"
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_SOURCE_DIR}/../tools/spv_header.py" "${NR_VK_OUT}/nr_vulkan_spv.h"
      "kNrReduceVk=${NR_VK_OUT}/reduce_vk.spv" "kNrComposeVk=${NR_VK_OUT}/compose_vk.spv"
    DEPENDS "${NR_VK_HLSL}" "${CMAKE_SOURCE_DIR}/../tools/spv_header.py" VERBATIM)
  target_sources(mfgunlock_native_xemfg PRIVATE "${NR_VK_OUT}/nr_vulkan_spv.h")
  target_include_directories(mfgunlock_native_xemfg PRIVATE "${NR_VK_OUT}" "${XEMFG_VULKAN_HEADERS}")
  target_compile_definitions(mfgunlock_native_xemfg PRIVATE MFGUNLOCK_NR_VULKAN)
endif()
add_executable(xemfg_window_tests "${CMAKE_SOURCE_DIR}/xemfg_window_tests.cpp" native_window.cpp)
target_compile_definitions(xemfg_window_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_link_libraries(xemfg_window_tests PRIVATE user32)
add_test(NAME xemfg_window_controls COMMAND xemfg_window_tests)
add_library(mfgunlock_window_analysis OBJECT EXCLUDE_FROM_ALL native_window.cpp)
target_compile_definitions(mfgunlock_window_analysis PRIVATE NOMINMAX UNICODE _UNICODE)
target_compile_options(mfgunlock_window_analysis PRIVATE /analyze /W4)
foreach(kind IN ITEMS v1 legacy)
  add_library(xemfg_reframework_${kind} SHARED "${CMAKE_SOURCE_DIR}/xemfg_reframework_fixture.cpp" "${CMAKE_SOURCE_DIR}/xemfg_reframework_fixture.rc")
  target_compile_definitions(xemfg_reframework_${kind} PRIVATE NOMINMAX UNICODE _UNICODE)
  target_link_libraries(xemfg_reframework_${kind} PRIVATE ole32)
  set_target_properties(xemfg_reframework_${kind} PROPERTIES OUTPUT_NAME "reframework-${kind}-fixture")
endforeach()
target_compile_definitions(xemfg_reframework_legacy PRIVATE REF_LEGACY)
add_executable(xemfg_reframework_tests "${CMAKE_SOURCE_DIR}/xemfg_reframework_tests.cpp" native_reframework.cpp)
target_compile_definitions(xemfg_reframework_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_link_libraries(xemfg_reframework_tests PRIVATE psapi bcrypt version ole32)
add_test(NAME xemfg_reframework_cooperation COMMAND xemfg_reframework_tests $<TARGET_FILE:xemfg_reframework_v1> $<TARGET_FILE:xemfg_reframework_legacy>)
set_tests_properties(xemfg_reframework_cooperation PROPERTIES TIMEOUT 20)
add_executable(xemfg_overlay_shortcut_tests "${CMAKE_SOURCE_DIR}/xemfg_overlay_shortcut_tests.cpp")
target_compile_definitions(xemfg_overlay_shortcut_tests PRIVATE NOMINMAX)
add_test(NAME xemfg_overlay_shortcuts COMMAND xemfg_overlay_shortcut_tests)
set_tests_properties(xemfg_window_controls PROPERTIES TIMEOUT 20)
add_executable(xemfg_latency_tests "${CMAKE_SOURCE_DIR}/xemfg_latency_tests.cpp" native_latency.cpp native_trace.cpp)
target_compile_definitions(xemfg_latency_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_latency_tests PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
target_link_libraries(xemfg_latency_tests PRIVATE d3d12 dxgi)
add_test(NAME xemfg_latency_translation COMMAND xemfg_latency_tests)
add_executable(xemfg_constants_tests "${CMAKE_SOURCE_DIR}/xemfg_constants_tests.cpp")
target_compile_definitions(xemfg_constants_tests PRIVATE NOMINMAX)
target_include_directories(xemfg_constants_tests PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME xemfg_constants_translation COMMAND xemfg_constants_tests)
add_executable(xemfg_dejitter_numeric "${CMAKE_SOURCE_DIR}/xemfg_dejitter_numeric.cpp" ${XEMFG_GPU_PASS_SOURCES})
target_include_directories(xemfg_dejitter_numeric PRIVATE "${XEMFG_SHADER_HEADERS}")
target_link_libraries(xemfg_dejitter_numeric PRIVATE d3d12 dxgi)
add_test(NAME xemfg_dejitter_numeric COMMAND xemfg_dejitter_numeric)
set_tests_properties(xemfg_dejitter_numeric PROPERTIES TIMEOUT 60)
add_executable(xemfg_ui_mask_numeric "${CMAKE_SOURCE_DIR}/xemfg_ui_mask_numeric.cpp" ${XEMFG_GPU_PASS_SOURCES})
target_include_directories(xemfg_ui_mask_numeric PRIVATE "${XEMFG_SHADER_HEADERS}")
target_link_libraries(xemfg_ui_mask_numeric PRIVATE d3d12 dxgi)
target_compile_definitions(xemfg_ui_mask_numeric PRIVATE NOMINMAX)
add_test(NAME xemfg_ui_mask_numeric COMMAND xemfg_ui_mask_numeric)
set_tests_properties(xemfg_ui_mask_numeric PROPERTIES TIMEOUT 60)
add_executable(xemfg_scrgb_numeric "${CMAKE_SOURCE_DIR}/xemfg_scrgb_numeric.cpp" ${XEMFG_GPU_PASS_SOURCES})
target_include_directories(xemfg_scrgb_numeric PRIVATE "${XEMFG_SHADER_HEADERS}")
target_link_libraries(xemfg_scrgb_numeric PRIVATE d3d12 dxgi)
target_compile_definitions(xemfg_scrgb_numeric PRIVATE NOMINMAX)
add_test(NAME xemfg_scrgb_numeric COMMAND xemfg_scrgb_numeric)
set_tests_properties(xemfg_scrgb_numeric PROPERTIES TIMEOUT 60)
add_executable(xemfg_trace_tests "${CMAKE_SOURCE_DIR}/xemfg_trace_tests.cpp" native_trace.cpp)
target_compile_definitions(xemfg_trace_tests PRIVATE NOMINMAX)
target_link_libraries(xemfg_trace_tests PRIVATE d3d12 dxgi)
add_test(NAME xemfg_stall_trace COMMAND xemfg_trace_tests)
set_tests_properties(xemfg_latency_translation PROPERTIES TIMEOUT 20)
add_executable(xemfg_ui_tests "${CMAKE_SOURCE_DIR}/xemfg_ui_tests.cpp" native_ui.cpp native_trace.cpp)
target_compile_definitions(xemfg_ui_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_ui_tests PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
target_link_libraries(xemfg_ui_tests PRIVATE d3d12 dxgi)
add_test(NAME xemfg_ui_composition COMMAND xemfg_ui_tests)
# 1.10.0 (dashdogy v1.7.1): the pacer's own tests replace the cadence test of the
# removed DLSS-G-style estimator (sdk_pacing_dlssg.h).
add_executable(xemfg_latency_pacing_tests "${CMAKE_SOURCE_DIR}/xemfg_latency_pacing_tests.cpp")
add_test(NAME xemfg_latency_pacing COMMAND xemfg_latency_pacing_tests)
add_executable(xemfg_pacing_diag_tests "${CMAKE_SOURCE_DIR}/xemfg_pacing_diag_tests.cpp")
add_test(NAME xemfg_pacing_diag COMMAND xemfg_pacing_diag_tests)
# 2.0.0 (dashdogy v1.8.0): the wrapped command lists, the pipeline cache and the flip queue's failure record.
add_executable(xemfg_wrapped_list_tests "${CMAKE_SOURCE_DIR}/xemfg_wrapped_list_tests.cpp")
add_test(NAME xemfg_wrapped_list COMMAND xemfg_wrapped_list_tests)
add_executable(xemfg_pipeline_blob_cache_tests "${CMAKE_SOURCE_DIR}/xemfg_pipeline_blob_cache_tests.cpp")
target_link_libraries(xemfg_pipeline_blob_cache_tests PRIVATE bcrypt)
foreach(case hits misses lifetime)
  add_test(NAME xemfg_pipeline_blob_cache_${case} COMMAND xemfg_pipeline_blob_cache_tests ${case})
endforeach()
add_executable(xemfg_flip_queue_tests "${CMAKE_SOURCE_DIR}/xemfg_flip_queue_tests.cpp")
foreach(case small failure pass lead margin evidence ahead ungated)
  add_test(NAME xemfg_flip_queue_${case} COMMAND xemfg_flip_queue_tests ${case})
endforeach()
foreach(target xemfg_wrapped_list_tests xemfg_pipeline_blob_cache_tests xemfg_flip_queue_tests)
  target_compile_definitions(${target} PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
endforeach()
# 2.0.0: the decoders of the live Dynamic MFG ceiling and frame generation preset, on NVIDIA's files when this PC
# has them (mapped, never run).
add_executable(dlssg_live_decode_tests "${CMAKE_SOURCE_DIR}/dlssg_live_decode_tests.cpp"
  vendor/third_party/minhook/src/hde/hde64.c)
target_compile_definitions(dlssg_live_decode_tests PRIVATE NOMINMAX)
file(GLOB DLSSG_LIVE_FILES "${CMAKE_SOURCE_DIR}/../build/runtime-*/vendor/sl.dlss_g.dll"
  "${CMAKE_SOURCE_DIR}/../build/runtime-*/vendor/nvngx_dlssg.dll")
add_test(NAME dlssg_live_decode COMMAND dlssg_live_decode_tests ${DLSSG_LIVE_FILES})
add_executable(xemfg_hud_input_tests "${CMAKE_SOURCE_DIR}/xemfg_hud_input_tests.cpp")
target_compile_definitions(xemfg_hud_input_tests PRIVATE NOMINMAX)
add_test(NAME xemfg_hud_inputs COMMAND xemfg_hud_input_tests)
add_executable(xemfg_frame_store_tests "${CMAKE_SOURCE_DIR}/xemfg_frame_store_tests.cpp")
target_compile_definitions(xemfg_frame_store_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_frame_store_tests PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${RENODX_SOURCE_DIR}/external/Streamline/include")
add_test(NAME xemfg_frame_store COMMAND xemfg_frame_store_tests)
add_executable(xemfg_profiles_tests "${CMAKE_SOURCE_DIR}/xemfg_profiles_tests.cpp")
target_compile_definitions(xemfg_profiles_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_profiles_tests PRIVATE "${RENODX_SOURCE_DIR}/external/json/include")
add_test(NAME xemfg_profiles COMMAND xemfg_profiles_tests "${CMAKE_CURRENT_SOURCE_DIR}/profiles.json")
add_executable(xemfg_async_log_tests "${CMAKE_SOURCE_DIR}/xemfg_async_log_tests.cpp")
add_test(NAME xemfg_async_log COMMAND xemfg_async_log_tests)
add_executable(xemfg_log_budget_tests "${CMAKE_SOURCE_DIR}/xemfg_log_budget_tests.cpp")
add_test(NAME xemfg_log_budget COMMAND xemfg_log_budget_tests)
add_executable(xemfg_display_cap_tests "${CMAKE_SOURCE_DIR}/xemfg_display_cap_tests.cpp")
add_test(NAME xemfg_display_cap COMMAND xemfg_display_cap_tests)
add_executable(xemfg_fence_wait_tests "${CMAKE_SOURCE_DIR}/xemfg_fence_wait_tests.cpp")
target_compile_definitions(xemfg_fence_wait_tests PRIVATE NOMINMAX)
target_link_libraries(xemfg_fence_wait_tests PRIVATE d3d12 dxgi)
add_test(NAME xemfg_fence_wait COMMAND xemfg_fence_wait_tests)
add_executable(xemfg_synthetic_queue_tests "${CMAKE_SOURCE_DIR}/xemfg_synthetic_queue_tests.cpp")
add_test(NAME xemfg_synthetic_queue COMMAND xemfg_synthetic_queue_tests)
add_executable(xemfg_diagnostics_tests "${CMAKE_SOURCE_DIR}/xemfg_diagnostics_tests.cpp" native_diagnostics.cpp)
add_test(NAME xemfg_cpu_diagnostics COMMAND xemfg_diagnostics_tests)
add_executable(xemfg_panel_preview "${CMAKE_SOURCE_DIR}/xemfg_panel_preview.cpp" native_panel.cpp native_controls.cpp native_diagnostics.cpp native_session.cpp native_compatibility.cpp native_trace.cpp native_reframework.cpp dependency_manager.cpp
  "${RENODX_SOURCE_DIR}/external/reshade/deps/imgui/imgui.cpp"
  "${RENODX_SOURCE_DIR}/external/reshade/deps/imgui/imgui_draw.cpp"
  "${RENODX_SOURCE_DIR}/external/reshade/deps/imgui/imgui_tables.cpp"
  "${RENODX_SOURCE_DIR}/external/reshade/deps/imgui/imgui_widgets.cpp")
target_compile_definitions(xemfg_panel_preview PRIVATE NOMINMAX UNICODE _UNICODE MFGUNLOCK_NATIVE_XEMFG MFGUNLOCK_UI_PREVIEW)
target_include_directories(xemfg_panel_preview PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell"
  "${RENODX_SOURCE_DIR}/external/Streamline/include" "${RENODX_SOURCE_DIR}/external/reshade"
  "${RENODX_SOURCE_DIR}/external/json/include")
target_link_libraries(xemfg_panel_preview PRIVATE d3d12 dxgi user32 ole32 windowscodecs bcrypt version psapi shell32)
# 1.10.0 (plan 3.2/5): image regression of the panel in its six languages.
add_executable(image_ssim "${CMAKE_SOURCE_DIR}/image_ssim.cpp")
target_link_libraries(image_ssim PRIVATE windowscodecs ole32)
add_test(NAME panel_images COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/panel_image_tests.py"
  --preview $<TARGET_FILE:xemfg_panel_preview> --ssim $<TARGET_FILE:image_ssim> --work "${CMAKE_BINARY_DIR}/ui-preview/i18n")
set_tests_properties(panel_images PROPERTIES RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
foreach(page RANGE 0 3)
  add_test(NAME xemfg_panel_page_${page} COMMAND xemfg_panel_preview "${CMAKE_BINARY_DIR}/ui-preview/page-${page}.png" ${page} 800)
  set_tests_properties(xemfg_panel_page_${page} PROPERTIES RUN_SERIAL TRUE)
endforeach()
add_test(NAME xemfg_panel_large_font COMMAND xemfg_panel_preview "${CMAKE_BINARY_DIR}/ui-preview/large-font.png" 0 460 22)
set_tests_properties(xemfg_panel_large_font PROPERTIES RUN_SERIAL TRUE)
add_test(NAME xemfg_panel_keyboard_navigation COMMAND xemfg_panel_preview "${CMAKE_BINARY_DIR}/ui-preview/navigation.png" 0 930 20 navigation)
add_test(NAME xemfg_panel_keyboard_navigation_compact COMMAND xemfg_panel_preview "${CMAKE_BINARY_DIR}/ui-preview/navigation-compact.png" 0 460 22 navigation)
set_tests_properties(xemfg_panel_keyboard_navigation xemfg_panel_keyboard_navigation_compact PROPERTIES RUN_SERIAL TRUE)
foreach(scenario IN ITEMS expanded performance pacing tooltip multiplier dependencies allsettings)
  set(page 0)
  if(scenario STREQUAL "expanded")
    set(page 2)
  elseif(scenario STREQUAL "performance" OR scenario STREQUAL "dependencies" OR scenario STREQUAL "allsettings")
    set(page 3)
  endif()
  add_test(NAME xemfg_panel_${scenario} COMMAND xemfg_panel_preview "${CMAKE_BINARY_DIR}/ui-preview/${scenario}.png" ${page} 800 16 ${scenario})
  set_tests_properties(xemfg_panel_${scenario} PROPERTIES RUN_SERIAL TRUE)
endforeach()
set(XEMFG_OFFLINE_RESHADE "" CACHE FILEPATH "Real ReShade addon-enabled DXGI loader for native bridge test")
if(XEMFG_OFFLINE_RESHADE AND XEMFG_OFFLINE_FG AND XEMFG_OFFLINE_LL)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  foreach(scenario IN ITEMS zero-resource jittered-motion simulation-sleep midsim-sleep struct-probe)
    add_test(NAME xemfg_native_${scenario} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --${scenario} --active-support)
    set_tests_properties(xemfg_native_${scenario} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  # Universality conformance matrix (docs/plan/xemfg-plano.md, item 1.9). Each
  # case asserts the target behavior. Cases labelled "backlog" still fail and
  # are excluded from the gate (ctest -LE backlog); a plan item that fixes one
  # removes it from XEMFG_BACKLOG.
  set(XEMFG_CONFORMANCE reflex-v2 reflex-next constants-v3 tag-next backbuffer-subrect
    menu-viewport-first late-interposer sl1-interposer sleep-gap constant-sleep-token late-interposer-hooked
    unsupported-dlssg learned-depth scrgb-output native-game-xefg ffx-adapter dlss-sr-adapter dlss-sr-default-off duplicate-tags reserved-state hud-srgb hud-typeless display-cap scrgb-hudless game-xefg-probe ffx-with-streamline
    ffx-with-reflex ffx-with-dlssg
    # 1.5.8: exclusive fullscreen on a DLSS-SR output (Metro Exodus report),
    # kept by the game and served as borderless.
    exclusive-transition exclusive-first exclusive-borderless exclusive-borderless-first exclusive-borderless-create
    # 1.7.1: evaluations ahead of their Presents (RDR2 on D3D12), and two evaluations in one frame.
    # 2.1.0: DLSS created before the hooks were in.
    dlss-sr-pipelined dlss-sr-double dlss-sr-late)
  set(XEMFG_BACKLOG)
  foreach(case IN LISTS XEMFG_CONFORMANCE)
    set(fixture $<TARGET_FILE:xemfg_streamline_fixture>)
    if(case STREQUAL "sl1-interposer")
      set(fixture $<TARGET_FILE:xemfg_sl1_fixture>)
    endif()
    set(extra)
    set(executable $<TARGET_FILE:xemfg_native_smoke>)
    if(case MATCHES "^ffx-")
      set(extra --ffx-fixture $<TARGET_FILE:xemfg_ffx_fixture>)
    endif()
    if(case MATCHES "^dlss-sr-" OR case MATCHES "^exclusive-")
      # No Streamline in this process: a dedicated NGX game executable.
      set(extra --ngx-fixture $<TARGET_FILE:xemfg_ngx_fixture>)
      set(executable $<TARGET_FILE:xemfg_ngx_smoke>)
    endif()
    add_test(NAME xemfg_conformance_${case} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe ${executable}
      --fixture ${fixture} --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --${case} ${extra})
    set_tests_properties(xemfg_conformance_${case} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
    if(case IN_LIST XEMFG_BACKLOG)
      set_tests_properties(xemfg_conformance_${case} PROPERTIES LABELS backlog)
    endif()
  endforeach()
  add_test(NAME dlssg_streamline_fixture COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/dlssg_streamline_tests.py" --directory "${CMAKE_BINARY_DIR}/dlssg-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:dlssg_streamline_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --ngx-fixture $<TARGET_FILE:xemfg_ngx_fixture>)
  set_tests_properties(dlssg_streamline_fixture PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  # 1.5.6: the constant-token game (Plague Tale) on the native Reflex route.
  add_test(NAME xemfg_conformance_reflex-constant-sleep-token COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --constant-sleep-token --latency-output Reflex)
  set_tests_properties(xemfg_conformance_reflex-constant-sleep-token PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  # Real Streamline runtimes: NVIDIA's Streamline_Sample built per SDK release
  # by tools/sl_sample.py under ${XEMFG_SL_SAMPLES_ROOT}/sample-<version>.
  set(XEMFG_SL_SAMPLES_ROOT "" CACHE PATH "Folder with sample-v2.x.y Streamline_Sample builds")
  if(XEMFG_SL_SAMPLES_ROOT)
    foreach(version IN ITEMS v2.7.32 v2.9.0 v2.11.1 v2.14.16)
      add_test(NAME xemfg_sl_sample_${version} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_SOURCE_DIR}/xemfg_sl_sample_tests.py" --bin "${XEMFG_SL_SAMPLES_ROOT}/sample-${version}/_bin"
        --addon $<TARGET_FILE:mfgunlock_native_xemfg> --reshade "${XEMFG_OFFLINE_RESHADE}"
        --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}")
      set_tests_properties(xemfg_sl_sample_${version} PROPERTIES RUN_SERIAL TRUE TIMEOUT 120
        LABELS sl_sample SKIP_REGULAR_EXPRESSION "SKIP:")
    endforeach()
    # 1.10.0 (plan 2.1/3.1): the RTX 20/30 admission on a simulated RTX 30
    # (SimulatePreAda=2), in the Rift Apart load order, judged by sl.log.
    add_test(NAME preada_admission_sl_sample COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/preada_admission_sample_tests.py" --bin "${XEMFG_SL_SAMPLES_ROOT}/sample-v2.14.16/_bin"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --work "${CMAKE_BINARY_DIR}/native-checks")
    # 1.10.0 (plan XMX/Vulkan/VRAM, items 4-5): DLSS-G forced into the SR-only
    # sample, and XMX generating in it, judged by sl.log and video memory.
    add_test(NAME force_fg_sl_sample COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/force_fg_sample_tests.py" --bin "${XEMFG_SL_SAMPLES_ROOT}/sample-v2.14.16/_bin"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}")
    set_tests_properties(force_fg_sl_sample PROPERTIES RUN_SERIAL TRUE TIMEOUT 240
      LABELS sl_sample SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP:")
    set_tests_properties(preada_admission_sl_sample PROPERTIES RUN_SERIAL TRUE TIMEOUT 240
      LABELS sl_sample SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP:")
    # 1.11.0 (R4): Add frame generation with the swap chain made on the hosted Streamline's factory.
    add_test(NAME host_sl_factory COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/host_sl_factory_tests.py" --app $<TARGET_FILE:ngx_sr_app>
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sl-bin "${XEMFG_SL_SAMPLES_ROOT}/sample-v2.14.16/_bin")
    set_tests_properties(host_sl_factory PROPERTIES RUN_SERIAL TRUE TIMEOUT 240
      LABELS sl_sample SKIP_RETURN_CODE 77 SKIP_REGULAR_EXPRESSION "SKIP:")
  endif()
  add_test(NAME xemfg_native_retained_legacy COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --legacy-factory --retained-output)
  set_tests_properties(xemfg_native_retained_legacy PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  add_test(NAME xemfg_runtime_analysis COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_runtime_analysis_tests.py")
  foreach(scenario IN ITEMS observer stale)
    set(extra --stale-input)
    if(scenario STREQUAL "observer")
      set(extra --steam-observer $<TARGET_FILE:xemfg_observer_fixture>)
    endif()
    add_test(NAME xemfg_native_${scenario}_isolation COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" ${extra})
    set_tests_properties(xemfg_native_${scenario}_isolation PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  add_test(NAME xemfg_native_capcom_flags COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --capcom-flags)
  set_tests_properties(xemfg_native_capcom_flags PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  foreach(scenario IN ITEMS detached not-tracked blocked invalid exception late legacy ambiguous)
    add_test(NAME xemfg_native_ref_${scenario} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}"
      --ref-v1 $<TARGET_FILE:xemfg_reframework_v1> --ref-legacy $<TARGET_FILE:xemfg_reframework_legacy> --reframework ${scenario})
    set_tests_properties(xemfg_native_ref_${scenario} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  add_test(NAME xemfg_native_retire_source_sleep COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --capcom-flags --latency-output Reflex --retire-sleep)
  set_tests_properties(xemfg_native_retire_source_sleep PROPERTIES RUN_SERIAL TRUE TIMEOUT 40)
  add_test(NAME xemfg_native_producer_shadow COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --producer-shadow --capcom-flags)
  set_tests_properties(xemfg_native_producer_shadow PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  foreach(route IN ITEMS XeLL Reflex)
    add_test(NAME xemfg_native_historical_markers_${route} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --legacy-markers --latency-output ${route})
    set_tests_properties(xemfg_native_historical_markers_${route} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
    add_test(NAME xemfg_native_tail_sleep_${route} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --tail-sleep --latency-output ${route})
    set_tests_properties(xemfg_native_tail_sleep_${route} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  # Dying Light 2's sequence before its first Present (log of 1.7.2).
  add_test(NAME xemfg_native_startup_teardown COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --legacy-factory --startup-teardown)
  set_tests_properties(xemfg_native_startup_teardown PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  foreach(scenario IN ITEMS mixed-markers alias-markers stall-trace queue-proxy parallel-factory foreign-refs retained-output secondary-viewport normal-depth hud-conflict)
    add_test(NAME xemfg_native_${scenario} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --${scenario})
    set_tests_properties(xemfg_native_${scenario} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  foreach(route IN ITEMS XeLL Reflex)
    add_test(NAME xemfg_native_legacy_${route} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --legacy-factory --latency-output ${route})
    set_tests_properties(xemfg_native_legacy_${route} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  set(XEMFG_OFFLINE_STREAMLINE "" CACHE PATH "Explicit real Streamline plugin directory for presentation ownership tests")
  if(XEMFG_OFFLINE_STREAMLINE)
    add_test(NAME xemfg_real_streamline_visible COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_streamline_recreate.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --reshade "${XEMFG_OFFLINE_RESHADE}" --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}"
      --streamline "${XEMFG_OFFLINE_STREAMLINE}" --generate --early-addon --visible-recreation)
    set_tests_properties(xemfg_real_streamline_visible PROPERTIES RUN_SERIAL TRUE TIMEOUT 85)
    foreach(route IN ITEMS XeLL Reflex)
      add_test(NAME xemfg_real_streamline_legacy_${route} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_SOURCE_DIR}/xemfg_streamline_recreate.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
        --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
        --reshade "${XEMFG_OFFLINE_RESHADE}" --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}"
        --streamline "${XEMFG_OFFLINE_STREAMLINE}" --generate --early-addon --legacy-factory --latency-output ${route})
      set_tests_properties(xemfg_real_streamline_legacy_${route} PROPERTIES RUN_SERIAL TRUE TIMEOUT 85)
    endforeach()
    foreach(route IN ITEMS XeLL Reflex)
      foreach(order IN ITEMS early late)
        set(startup_flags)
        if(order STREQUAL "early")
          list(APPEND startup_flags --early-addon)
        endif()
        add_test(NAME xemfg_real_streamline_${route}_${order} COMMAND "${Python3_EXECUTABLE}"
          "${CMAKE_SOURCE_DIR}/xemfg_streamline_recreate.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
          --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
          --reshade "${XEMFG_OFFLINE_RESHADE}" --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}"
          --streamline "${XEMFG_OFFLINE_STREAMLINE}" --generate --latency-output ${route} ${startup_flags})
        set_tests_properties(xemfg_real_streamline_${route}_${order} PROPERTIES RUN_SERIAL TRUE TIMEOUT 85)
      endforeach()
    endforeach()
  endif()
  foreach(layout IN ITEMS storage-only preloaded-storage mutated-storage missing)
    add_test(NAME xemfg_native_runtime_${layout} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --runtime-layout ${layout})
    set_tests_properties(xemfg_native_runtime_${layout} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  # 1.5.5: a game presenting with VSync is reported (and overridden only when
  # the user turns on ForceVSyncOff); native_summary is written meanwhile.
  foreach(vsync IN ITEMS reported forced-off)
    set(vsync_flags --game-vsync)
    if(vsync STREQUAL "forced-off")
      list(APPEND vsync_flags --force-vsync-off)
    endif()
    add_test(NAME xemfg_native_game_vsync_${vsync} COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" ${vsync_flags} --active-support)
    set_tests_properties(xemfg_native_game_vsync_${vsync} PROPERTIES RUN_SERIAL TRUE TIMEOUT 150)
  endforeach()
  foreach(multiplier IN ITEMS 2 3 4 6)
  add_test(NAME xemfg_native_reshade_${multiplier}x COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
    --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
    --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --multiplier ${multiplier} --overlay-keys)
  set_tests_properties(xemfg_native_reshade_${multiplier}x PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE)
  endforeach()
  foreach(multiplier IN ITEMS 2 3 4 6)
    add_test(NAME xemfg_native_reflex_${multiplier}x COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_SOURCE_DIR}/xemfg_native_tests.py" --directory "${CMAKE_BINARY_DIR}/native-checks"
      --addon $<TARGET_FILE:mfgunlock_native_xemfg> --exe $<TARGET_FILE:xemfg_native_smoke>
      --fixture $<TARGET_FILE:xemfg_streamline_fixture> --reshade "${XEMFG_OFFLINE_RESHADE}"
      --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --multiplier ${multiplier} --latency-output Reflex)
    set_tests_properties(xemfg_native_reflex_${multiplier}x PROPERTIES TIMEOUT 150 RUN_SERIAL TRUE)
  endforeach()
endif()

add_executable(xemfg_provider_probe "${CMAKE_SOURCE_DIR}/xemfg_provider_probe.cpp"
  vendor/host_unlock.cpp vendor/runtime_payload.cpp
  "${XEMFG_GENERATED}/embedded_xess_programs.rc" "${XEMFG_INPUTS}/embedded_xess_shaders.rc")
target_compile_definitions(xemfg_provider_probe PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_provider_probe PRIVATE vendor "${XEMFG_INPUTS}" "${XEMFG_GENERATED}")
target_link_libraries(xemfg_provider_probe PRIVATE bcrypt)
set(XEMFG_OFFLINE_FG "" CACHE FILEPATH "Explicit local XeSS-FG provider to probe")
set(XEMFG_OFFLINE_LL "" CACHE FILEPATH "Explicit local XeLL provider to probe")
if(XEMFG_OFFLINE_FG AND XEMFG_OFFLINE_LL)
  add_test(NAME xemfg_provider_patch_restore COMMAND xemfg_provider_probe "${XEMFG_OFFLINE_FG}" "${XEMFG_OFFLINE_LL}")
endif()
add_library(xemfg_host_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_host_fixture.cpp" "${CMAKE_SOURCE_DIR}/xemfg_host_fixture.rc"
  vendor/third_party/minhook/src/buffer.c vendor/third_party/minhook/src/hook.c
  vendor/third_party/minhook/src/trampoline.c vendor/third_party/minhook/src/hde/hde64.c)
target_compile_definitions(xemfg_host_fixture PRIVATE UNICODE _UNICODE NOMINMAX)
target_include_directories(xemfg_host_fixture PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell")
target_link_libraries(xemfg_host_fixture PRIVATE d3d12 dxgi user32)
add_executable(xemfg_runtime_smoke "${CMAKE_SOURCE_DIR}/xemfg_runtime_smoke.cpp")
add_executable(xemfg_loader_smoke "${CMAKE_SOURCE_DIR}/xemfg_loader_smoke.cpp")
target_compile_definitions(xemfg_loader_smoke PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_loader_smoke PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg")
target_link_libraries(xemfg_loader_smoke PRIVATE "${XEMFG_SDK_ROOT}/lib/libxess_fg.lib")
add_executable(xemfg_optiscaler_present_smoke "${CMAKE_SOURCE_DIR}/xemfg_optiscaler_present_smoke.cpp")
target_compile_definitions(xemfg_optiscaler_present_smoke PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_optiscaler_present_smoke PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg")
target_link_libraries(xemfg_optiscaler_present_smoke PRIVATE "${XEMFG_SDK_ROOT}/lib/libxess_fg.lib" d3d12 dxgi user32)
add_library(xemfg_foreign_fixture SHARED "${CMAKE_SOURCE_DIR}/xemfg_foreign_fixture.cpp")
target_include_directories(xemfg_foreign_fixture PRIVATE "${XEMFG_SDK_ROOT}/inc/xess_fg")
target_link_libraries(xemfg_foreign_fixture PRIVATE "${XEMFG_SDK_ROOT}/lib/libxess_fg.lib")
add_executable(xemfg_module_snapshot_tests "${CMAKE_SOURCE_DIR}/xemfg_module_snapshot_tests.cpp")
target_compile_definitions(xemfg_module_snapshot_tests PRIVATE NOMINMAX UNICODE _UNICODE)
target_link_libraries(xemfg_module_snapshot_tests PRIVATE version)
add_test(NAME xemfg_module_snapshot COMMAND xemfg_module_snapshot_tests $<TARGET_FILE:xemfg_host_fixture>)
set(XEMFG_OFFLINE_HOST "" CACHE FILEPATH "Explicit OptiScaler 10 loader for the cold-start regression test")
if(XEMFG_OFFLINE_HOST AND XEMFG_OFFLINE_FG AND XEMFG_OFFLINE_LL)
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  add_test(NAME xemfg_loader_startup COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode loader --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_loader_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host "${XEMFG_OFFLINE_HOST}")
  add_test(NAME xemfg_early_sdk_lifecycle COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode early-lifecycle --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_runtime_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host $<TARGET_FILE:xemfg_host_fixture>)
  add_test(NAME xemfg_host_redirect_lifecycle COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode redirect-lifecycle --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_runtime_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host $<TARGET_FILE:xemfg_host_fixture>)
  add_test(NAME xemfg_optiscaler_present COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode optiscaler-present --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_optiscaler_present_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host "${XEMFG_OFFLINE_HOST}")
  add_test(NAME xemfg_native_context_publication_guard COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode optiscaler-live-native --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_optiscaler_present_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host "${XEMFG_OFFLINE_HOST}"
    --foreign-fixture $<TARGET_FILE:xemfg_foreign_fixture>)
  add_test(NAME xemfg_game_first_shared_model COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/xemfg_startup_tests.py"
    --mode optiscaler-game-first --directory "${CMAKE_BINARY_DIR}/xemfg-checks"
    --plugin $<TARGET_FILE:mfgunlock_xemfg> --executable $<TARGET_FILE:xemfg_optiscaler_present_smoke>
    --sdk-fg "${XEMFG_OFFLINE_FG}" --sdk-ll "${XEMFG_OFFLINE_LL}" --host "${XEMFG_OFFLINE_HOST}")
  set_tests_properties(xemfg_loader_startup xemfg_early_sdk_lifecycle xemfg_host_redirect_lifecycle xemfg_optiscaler_present xemfg_native_context_publication_guard xemfg_game_first_shared_model PROPERTIES TIMEOUT 45)
endif()

add_executable(xemfg_reshade_panel_input "${CMAKE_SOURCE_DIR}/xemfg_reshade_panel_input.cpp")
target_compile_definitions(xemfg_reshade_panel_input PRIVATE NOMINMAX UNICODE _UNICODE)
target_include_directories(xemfg_reshade_panel_input PRIVATE "${RENODX_SOURCE_DIR}/external/reshade" "${RENODX_SOURCE_DIR}/external/reshade/include")
target_link_libraries(xemfg_reshade_panel_input PRIVATE d3d12 dxgi user32)

add_subdirectory("${CMAKE_SOURCE_DIR}/xemfg_cuda" "${CMAKE_BINARY_DIR}/xemfg-cuda")

# Targets that include native_internal.hpp own an Output, hence the pass.
foreach(target IN ITEMS xemfg_latency_tests xemfg_ui_tests xemfg_panel_preview)
  target_sources(${target} PRIVATE ${XEMFG_GPU_PASS_SOURCES})
  target_include_directories(${target} PRIVATE "${XEMFG_SHADER_HEADERS}")
endforeach()

# 1.7 (plan F): the xvk D3D12-on-Vulkan layer (vendor/xvk, from dashdogy's MFG
# Unlocker v1.7.0, MIT) for XeMFG on Vulkan games. Built only when the Khronos
# Vulkan headers and the locally extracted SPIR-V program set exist
# (tools/extract_xvk_programs.py): the SPIR-V derives from Intel's DXIL and is
# never committed.
if(EXISTS "${XEMFG_VULKAN_HEADERS}/vulkan/vulkan.h" AND EXISTS "${XEMFG_XVK_PROGRAMS}/programs.json")
  find_package(Python3 COMPONENTS Interpreter REQUIRED)
  set(XEMFG_XVK_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/xvk")
  add_custom_command(OUTPUT "${XEMFG_XVK_GENERATED}/embedded_xvk_programs.generated.h" "${XEMFG_XVK_GENERATED}/embedded_xvk_programs.rc"
      "${XEMFG_XVK_GENERATED}/vk_input_copy_spv.h"
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/../../../../tools/generate_xvk_programs.py"
      "${XEMFG_XVK_PROGRAMS}" "${XEMFG_XVK_GENERATED}"
    DEPENDS "${XEMFG_XVK_PROGRAMS}/programs.json" "${XEMFG_XVK_PROGRAMS}/SHA256SUMS.txt"
      "${XEMFG_XVK_PROGRAMS}/vk_input_copy_0.spv" "${XEMFG_XVK_PROGRAMS}/vk_input_copy_1.spv"
      "${XEMFG_XVK_PROGRAMS}/vk_input_copy_2.spv"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../../../tools/generate_xvk_programs.py" VERBATIM)
  file(GLOB XEMFG_XVK_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/vendor/xvk/*.cpp")
  add_library(xemfg_xvk STATIC ${XEMFG_XVK_SOURCES} "${XEMFG_XVK_GENERATED}/embedded_xvk_programs.generated.h")
  target_include_directories(xemfg_xvk PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/vendor/xvk" "${XEMFG_XVK_GENERATED}"
    "${XEMFG_VULKAN_HEADERS}")
  target_compile_definitions(xemfg_xvk PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
  target_compile_options(xemfg_xvk PRIVATE /utf-8 /bigobj)
  set_target_properties(xemfg_xvk PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  target_link_libraries(xemfg_xvk PUBLIC d3d12 dxgi bcrypt)
  set(XEMFG_XVK_AVAILABLE ON)
  # The Vulkan host (vendor/xvkhost, same release) and the addon's vulkan-1 and
  # NGX Vulkan hooks (native_vulkan.cpp). The program set is embedded as RCDATA
  # 7400+ in the addon itself (vk_host passes its own module to xvk).
  target_sources(mfgunlock_native_xemfg PRIVATE vendor/xvkhost/vk_host.cpp vendor/xvkhost/xess/host_xell_binding.cpp
    vendor/xvkhost/vk_provider.cpp vendor/xvkhost/xefg_internal.cpp vendor/xvkhost/xess/ngx_provider_local.cpp native_vulkan.cpp sl_vulkan.cpp
    "${XEMFG_XVK_GENERATED}/vk_input_copy_spv.h" "${XEMFG_XVK_GENERATED}/embedded_xvk_programs.rc")
  target_include_directories(mfgunlock_native_xemfg PRIVATE vendor/xvkhost)
  # 1.10.0: the provider headers include vulkan.h before xvk.h could select the Win32 platform.
  target_compile_definitions(mfgunlock_native_xemfg PRIVATE MFGUNLOCK_XEMFG_VULKAN VK_USE_PLATFORM_WIN32_KHR)
  target_link_libraries(mfgunlock_native_xemfg PRIVATE xemfg_xvk)
  add_executable(xemfg_vulkan_policy_tests "${CMAKE_SOURCE_DIR}/xemfg_vulkan_policy_tests.cpp")
  target_include_directories(xemfg_vulkan_policy_tests PRIVATE "${XEMFG_VULKAN_HEADERS}")
  set_target_properties(xemfg_vulkan_policy_tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
  add_test(NAME xemfg_vulkan_policy COMMAND xemfg_vulkan_policy_tests)
  # 1.11.0 (plan item A5): sl_vulkan_queues.hpp, pure.
  add_executable(xemfg_vulkan_queue_tests "${CMAKE_SOURCE_DIR}/xemfg_vulkan_queue_tests.cpp")
  set_target_properties(xemfg_vulkan_queue_tests PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)
  add_test(NAME xemfg_vulkan_queue COMMAND xemfg_vulkan_queue_tests)
  # 2.0.0: a Vulkan game with DLSS SR only that looks at the GPU through D3D12 first (RDR2).
  add_executable(ngx_sr_vk_app "${CMAKE_SOURCE_DIR}/ngx_sr_vk_app.cpp")
  target_compile_definitions(ngx_sr_vk_app PRIVATE NOMINMAX UNICODE _UNICODE)
  target_include_directories(ngx_sr_vk_app PRIVATE "${XEMFG_VULKAN_HEADERS}"
    "${RENODX_SOURCE_DIR}/external/Streamline/include"
    "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
  target_compile_features(ngx_sr_vk_app PRIVATE cxx_std_20)
  target_link_libraries(ngx_sr_vk_app PRIVATE d3d12 dxgi dxguid user32 advapi32 winmm)
  target_include_directories(ngx_sr_app PRIVATE "${XEMFG_VULKAN_HEADERS}")  # --vulkan-probe
  # 2.0.0: a Vulkan game without DLSS (scene_feed/feed_vulkan.cpp).
  add_executable(scene_vk_app "${CMAKE_SOURCE_DIR}/scene_vk_app.cpp")
  target_compile_definitions(scene_vk_app PRIVATE NOMINMAX UNICODE _UNICODE)
  target_include_directories(scene_vk_app PRIVATE "${XEMFG_VULKAN_HEADERS}")
  target_compile_features(scene_vk_app PRIVATE cxx_std_20)
  target_link_libraries(scene_vk_app PRIVATE user32 winmm)
endif()
