# SPDX-License-Identifier: MIT
# 2.0.0: the tests of src/addons/mfgunlock/scene_feed/vendor, from MFG-Unlocker (dashdogy, MIT) with it: the decisions
# on the CPU, and the observers, the composer, the layer view and the DirectX 11 bridge on WARP. Built on its own:
#   cmake -S tests/scene_feed -B build/scene-feed-tests [-DXEMFG_FXC=<x64 fxc.exe>] [-DNGX_INCLUDE=<ngx-sdk/include>]
cmake_minimum_required(VERSION 3.24)
project(SceneFeedTests LANGUAGES C CXX)
set(FEED "${CMAKE_CURRENT_LIST_DIR}/../../src/addons/mfgunlock/scene_feed")
set(NATIVE "${FEED}/vendor")
set(MINHOOK "${FEED}/../xemfg/vendor/third_party/minhook")
if(NOT XEMFG_FXC)
  file(GLOB _fxc "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/fxc.exe")
  list(GET _fxc -1 XEMFG_FXC)
endif()
set(DEFINITIONS UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
enable_testing()
# What the modules ask of the addon (feed_host.hpp): nothing, here.
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/feed_stub.cpp" [[
#include "feed_host.hpp"
namespace mfgunlock::scenefeed { const Callbacks& callbacks() noexcept { static const Callbacks none; return none; } }
namespace standalone_ui { std::wstring SettingsPath(const char*) { return {}; } }
]])
add_library(SceneFeedMinHook STATIC "${CMAKE_CURRENT_BINARY_DIR}/feed_stub.cpp" "${MINHOOK}/src/buffer.c" "${MINHOOK}/src/hook.c" "${MINHOOK}/src/trampoline.c"
  "${MINHOOK}/src/hde/hde64.c")
target_include_directories(SceneFeedMinHook PUBLIC "${MINHOOK}/include" PRIVATE "${FEED}")
target_compile_features(SceneFeedMinHook PRIVATE cxx_std_20)
foreach(test live_policy d3d12_bindings driver_cache engine_fingerprint game_inputs ue3_policy mip_bias_policy unity_urp
    game_files latency_ping unreal_cvars vulkan_observer fromsoft_screen held_mouse)
  add_executable(${test}_tests ${test}_tests.cpp)
  target_compile_features(${test}_tests PRIVATE cxx_std_20)
  target_include_directories(${test}_tests PRIVATE "${FEED}/shim" "${FEED}" "${NATIVE}")
  target_compile_definitions(${test}_tests PRIVATE ${DEFINITIONS})
  target_compile_options(${test}_tests PRIVATE /utf-8)
  add_test(NAME scenefeed-${test} COMMAND ${test}_tests)
endforeach()
target_sources(fromsoft_screen_tests PRIVATE "${NATIVE}/scene_feed/fromsoft_screen.cpp")
# 2.0.0: XeMFG's Dynamic count on Vulkan ("At least" returns from 3x to 2x under V-Sync).
add_executable(xemfg_dynamic_count_tests xemfg_dynamic_count_tests.cpp)
target_compile_features(xemfg_dynamic_count_tests PRIVATE cxx_std_20)
target_include_directories(xemfg_dynamic_count_tests PRIVATE "${FEED}/../xemfg/vendor/xvkhost")
target_compile_definitions(xemfg_dynamic_count_tests PRIVATE ${DEFINITIONS})
add_test(NAME xemfg-dynamic-count COMMAND xemfg_dynamic_count_tests)
# A DirectX 11 game's own DLSS call, read on WARP textures (NGX's headers only).
set(NGX_INCLUDE "${CMAKE_CURRENT_LIST_DIR}/../../../renodx-build/external/Streamline/external/ngx-sdk/include" CACHE PATH "NGX SDK headers")
add_executable(dlss11_inputs_tests dlss11_inputs_tests.cpp)
target_compile_features(dlss11_inputs_tests PRIVATE cxx_std_20)
target_include_directories(dlss11_inputs_tests PRIVATE "${FEED}/shim" "${NATIVE}" "${NGX_INCLUDE}")
target_compile_definitions(dlss11_inputs_tests PRIVATE ${DEFINITIONS})
target_compile_options(dlss11_inputs_tests PRIVATE /utf-8 /FIinitializer_list)
target_link_libraries(dlss11_inputs_tests PRIVATE d3d11)
add_test(NAME scenefeed-dlss11-inputs COMMAND dlss11_inputs_tests)
include("${NATIVE}/scene_feed/shaders.cmake")
foreach(name live_d3d11 live_d3d12 live_bridge live_compose layer_view)
  add_executable(${name}_warp ${name}_warp_test.cpp "${NATIVE}/scene_feed/${name}.cpp")
  scenefeed_use_shaders(${name}_warp)
  target_compile_features(${name}_warp PRIVATE cxx_std_20)
  target_include_directories(${name}_warp PRIVATE "${FEED}/shim" "${NATIVE}")
  target_compile_definitions(${name}_warp PRIVATE ${DEFINITIONS} MFG_SCENEFEED_TESTING=1)
  target_compile_options(${name}_warp PRIVATE /utf-8 /bigobj)
  target_link_libraries(${name}_warp PRIVATE SceneFeedMinHook d3d11 d3d12 dxgi d3dcompiler)
  add_test(NAME scenefeed-${name}-warp COMMAND ${name}_warp)
  set_tests_properties(scenefeed-${name}-warp PROPERTIES SKIP_RETURN_CODE 77)
endforeach()
target_sources(live_bridge_warp PRIVATE "${NATIVE}/scene_feed/bridge_back.cpp")
# Unity's device is single-threaded; the debug layer checks every barrier the observer records.
add_test(NAME scenefeed-live_d3d11-warp-single-threaded COMMAND live_d3d11_warp --single-threaded)
add_test(NAME scenefeed-live_d3d12-warp-debug-layer COMMAND live_d3d12_warp --debug-layer)
set_tests_properties(scenefeed-live_d3d11-warp-single-threaded scenefeed-live_d3d12-warp-debug-layer PROPERTIES SKIP_RETURN_CODE 77)
# The Vulkan front between a real Vulkan device and DirectX 12 on the same card (77 where there is none). The input
# copy's shader comes from the product's build.
set(XEMFG_VULKAN_HEADERS "${CMAKE_CURRENT_LIST_DIR}/../../build/deps/vulkan-headers/include" CACHE PATH "Vulkan headers")
set(XVK_GENERATED "${CMAKE_CURRENT_LIST_DIR}/../../build/native/xemfg/xvk" CACHE PATH "Folder of vk_input_copy_spv.h")
if(EXISTS "${XEMFG_VULKAN_HEADERS}/vulkan/vulkan.h" AND EXISTS "${XVK_GENERATED}/vk_input_copy_spv.h")
  add_executable(vulkan_front_gpu vulkan_front_gpu_test.cpp "${NATIVE}/scene_feed/vulkan_front.cpp" "${NATIVE}/scene_feed/bridge_back.cpp"
    "${NATIVE}/scene_feed/vulkan_input_ring.cpp" "${NATIVE}/scene_feed/vulkan_observer.cpp")
  scenefeed_use_shaders(vulkan_front_gpu)
  add_executable(vulkan_dlss_parameters_tests vulkan_dlss_parameters_tests.cpp)
  foreach(name vulkan_front_gpu vulkan_dlss_parameters_tests)
    target_compile_features(${name} PRIVATE cxx_std_20)
    target_include_directories(${name} PRIVATE "${FEED}/shim" "${NATIVE}" "${XEMFG_VULKAN_HEADERS}" "${XVK_GENERATED}" "${NGX_INCLUDE}")
    target_compile_definitions(${name} PRIVATE ${DEFINITIONS} MFG_SCENEFEED_TESTING=1)
    target_compile_options(${name} PRIVATE /utf-8 /bigobj)
  endforeach()
  target_link_libraries(vulkan_front_gpu PRIVATE d3d12 dxgi)
  add_test(NAME scenefeed-vulkan-dlss-parameters COMMAND vulkan_dlss_parameters_tests)
  add_test(NAME scenefeed-vulkan-front-gpu COMMAND vulkan_front_gpu)
  set_tests_properties(scenefeed-vulkan-front-gpu PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
endif()
