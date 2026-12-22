# SPDX-License-Identifier: MIT
# 1.13.1: the tests of src/addons/mfgunlock/scene_feed/vendor, from MFG-Unlocker (dashdogy, MIT) with it: the decisions
# on the CPU, and the observers, the composer, the layer view and the DirectX 11 bridge on WARP. Built on its own:
#   cmake -S tests/scene_feed -B build/scene-feed-tests -DXEMFG_FXC=<x64 fxc.exe>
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
foreach(test live_policy d3d12_bindings driver_cache engine_fingerprint game_inputs ue3_policy mip_bias_policy unity_urp)
  add_executable(${test}_tests ${test}_tests.cpp)
  target_compile_features(${test}_tests PRIVATE cxx_std_20)
  target_include_directories(${test}_tests PRIVATE "${FEED}/shim" "${NATIVE}")
  target_compile_definitions(${test}_tests PRIVATE ${DEFINITIONS})
  target_compile_options(${test}_tests PRIVATE /utf-8)
  add_test(NAME scenefeed-${test} COMMAND ${test}_tests)
endforeach()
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
