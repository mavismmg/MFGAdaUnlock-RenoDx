# SPDX-License-Identifier: MIT
# 2.0.0: the scene feed (DLSS and frame generation in games without DLSS). feed_host.hpp says what it is.
# Its own static library: shim/rename.h renames the helpers it shares with xemfg/vendor.
set(SCENE_FEED_DIR "${CMAKE_CURRENT_LIST_DIR}")
add_library(mfgunlock_scene_feed STATIC EXCLUDE_FROM_ALL
  feed_host.cpp feed_chain.cpp feed_vulkan.cpp game32/serve64.cpp shim_impl.cpp shim_version.cpp shim_minhook.cpp
  vendor/overlay_back_buffers.cpp
  vendor/scene_feed/live.cpp vendor/scene_feed/live_d3d12.cpp vendor/scene_feed/live_d3d11.cpp
  vendor/scene_feed/live_compose.cpp vendor/scene_feed/live_bridge.cpp vendor/scene_feed/bridge_back.cpp vendor/scene_feed/seat_dlssg.cpp
  vendor/scene_feed/layer_view.cpp vendor/scene_feed/unity_screen.cpp vendor/scene_feed/unreal_cvars.cpp
  vendor/scene_feed/fromsoft_screen.cpp vendor/scene_feed/ue3_screen.cpp vendor/scene_feed/creation_screen.cpp vendor/scene_feed/discovery.cpp
  vendor/scene_feed/vulkan_front.cpp vendor/scene_feed/vulkan_input_ring.cpp vendor/scene_feed/vulkan_observer.cpp
  vendor/scene_feed/vulkan_game_inputs.cpp vendor/game_inputs/game_inputs.cpp vendor/game_inputs/game_inputs_fg.cpp)
# Vulkan games (vendor/scene_feed/vulkan_front.h): Khronos' headers, and MFG-Unlocker's input copy shader as SPIR-V.
if(NOT EXISTS "${XEMFG_VULKAN_HEADERS}/vulkan/vulkan.h")
  message(FATAL_ERROR "The scene feed needs the Khronos Vulkan headers (1.4): set XEMFG_VULKAN_HEADERS to their include directory")
endif()
if(EXISTS "${XEMFG_XVK_PROGRAMS}/programs.json")
  set(SCENE_FEED_SPV "${CMAKE_CURRENT_BINARY_DIR}/../xvk")  # written for xemfg_xvk
  set(SCENE_FEED_SPV_TARGET xemfg_xvk)
else()
  # Without the shader a Vulkan game's own inputs are not copied; the feed works from the picture.
  set(SCENE_FEED_SPV "${CMAKE_CURRENT_BINARY_DIR}/no_spv")
  file(WRITE "${SCENE_FEED_SPV}/vk_input_copy_spv.h" "#pragma once\n#include <cstdint>\nnamespace xess_vulkan::input_copy {\ninline constexpr uint32_t shader0[]={0}, shader1[]={0}, shader2[]={0};\n}\n")
endif()
target_include_directories(mfgunlock_scene_feed PRIVATE "${SCENE_FEED_SPV}" "${XEMFG_VULKAN_HEADERS}")
if(SCENE_FEED_SPV_TARGET)
  add_dependencies(mfgunlock_scene_feed ${SCENE_FEED_SPV_TARGET})
endif()
include(vendor/scene_feed/shaders.cmake)
scenefeed_use_shaders(mfgunlock_scene_feed)
include(vendor/scene_feed/unity/managed.cmake)
target_compile_features(mfgunlock_scene_feed PRIVATE cxx_std_20)
target_compile_definitions(mfgunlock_scene_feed PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN MFG_UNLOCK_XESS=1)
target_compile_options(mfgunlock_scene_feed PRIVATE /bigobj /utf-8 /Zi "/FI${SCENE_FEED_DIR}/shim/rename.h")
target_include_directories(mfgunlock_scene_feed PRIVATE shim vendor
  "${SCENE_FEED_DIR}/../xemfg/vendor/third_party/minhook/include"
  "${XEMFG_SDK_ROOT}/inc/xess_fg" "${XEMFG_SDK_ROOT}/inc/xell")
target_include_directories(mfgunlock_scene_feed SYSTEM PRIVATE
  "${RENODX_SOURCE_DIR}/external/Streamline/include"
  "${RENODX_SOURCE_DIR}/external/Streamline/external/ngx-sdk/include")
set_target_properties(mfgunlock_scene_feed PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
