# SPDX-License-Identifier: MIT
# 1.12.2 (item 4, stage 2): MFG Unlock standalone, for games without ReShade.
#
# A project of its own, so the .addon64 build (tests/CMakeLists.txt) is unchanged. It builds ReShade's
# core (BSD-3-Clause, crosire) from RENODX_SOURCE_DIR/external/reshade, prepared by prepare_core.py, and
# embeds the release add-on unchanged:
#
#   cmake -S src/addons/mfgunlock/standalone -B build/standalone -G "Visual Studio 17 2022" -A x64
#         -DRENODX_SOURCE_DIR=C:/path/renodx -DMFGUNLOCK_ADDON=C:/path/renodx-mfgunlock.addon64
#   cmake --build build/standalone --config Release --target mfgunlock_standalone
#
# Output: build/standalone/Release/mfgunlock-standalone.dll, renamed on install to the proxy name.
cmake_minimum_required(VERSION 3.23)
project(MFGUnlockStandalone LANGUAGES C CXX ASM_MASM)

set(RENODX_SOURCE_DIR "" CACHE PATH "RenoDX checkout (its external/reshade is ReShade's source)")
set(MFGUNLOCK_ADDON "" CACHE FILEPATH "The release renodx-mfgunlock.addon64 to embed")
set(MFGUNLOCK_STANDALONE_VERSION "1.12.2" CACHE STRING "Version written into the core's version resource")
set(FXC_EXECUTABLE "" CACHE FILEPATH "fxc.exe from the Windows SDK")

if(NOT EXISTS "${RENODX_SOURCE_DIR}/external/reshade/source/dll_main.cpp")
  message(FATAL_ERROR "RENODX_SOURCE_DIR must point to a RenoDX checkout with external/reshade")
endif()
if(NOT EXISTS "${MFGUNLOCK_ADDON}")
  message(FATAL_ERROR "MFGUNLOCK_ADDON must name the built renodx-mfgunlock.addon64")
endif()
if(NOT FXC_EXECUTABLE)
  file(GLOB _fxc LIST_DIRECTORIES false "C:/Program Files (x86)/Windows Kits/10/bin/*/x64/fxc.exe")
  list(SORT _fxc ORDER DESCENDING)
  list(GET _fxc 0 _first)
  set(FXC_EXECUTABLE "${_first}" CACHE FILEPATH "" FORCE)
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

set(_prepared "${CMAKE_BINARY_DIR}/prepared")
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/prepare_core.py"
          "${RENODX_SOURCE_DIR}/external/reshade" "${_prepared}" "${CMAKE_CURRENT_SOURCE_DIR}"
          "${FXC_EXECUTABLE}" "${MFGUNLOCK_STANDALONE_VERSION}"
  RESULT_VARIABLE _prepare_result)
if(NOT _prepare_result EQUAL 0)
  message(FATAL_ERROR "prepare_core.py failed")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${CMAKE_CURRENT_SOURCE_DIR}/prepare_core.py"
  "${CMAKE_CURRENT_SOURCE_DIR}/forward_winmm.txt"
  "${CMAKE_CURRENT_SOURCE_DIR}/forward_version.txt")

add_subdirectory("${_prepared}/reshade" core)

# The export stubs, assembled on their own: ReShade's compile options are C++ only.
add_library(mfgunlock_stubs OBJECT "${_prepared}/gen/stubs.asm")

set(MFGUNLOCK_ADDON_RC_PATH "${MFGUNLOCK_ADDON}")
string(REPLACE "/" "\\\\" MFGUNLOCK_ADDON_RC_PATH "${MFGUNLOCK_ADDON_RC_PATH}")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/standalone.rc.in" "${CMAKE_BINARY_DIR}/standalone.rc" @ONLY)
set_source_files_properties("${CMAKE_BINARY_DIR}/standalone.rc" PROPERTIES OBJECT_DEPENDS "${MFGUNLOCK_ADDON}")

target_sources(ReShade PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/standalone_main.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/standalone_exports.hpp"
  "${_prepared}/gen/export_table.cpp"
  $<TARGET_OBJECTS:mfgunlock_stubs>
  "${_prepared}/gen/exports.def"
  "${CMAKE_BINARY_DIR}/standalone.rc")
target_include_directories(ReShade PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(ReShade PRIVATE shell32 ole32)
set_target_properties(ReShade PROPERTIES OUTPUT_NAME "mfgunlock-standalone" SUFFIX ".dll")
# The DLL to ship: the core's, with its ReShade API exports hidden (hide_exports.py); the core gives
# them their names back when it starts. build/standalone/<config>/mfgunlock-standalone.dll
add_custom_target(mfgunlock_standalone ALL
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/$<CONFIG>"
  COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:ReShade>" "${CMAKE_BINARY_DIR}/$<CONFIG>/mfgunlock-standalone.dll"
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/hide_exports.py" "${CMAKE_BINARY_DIR}/$<CONFIG>/mfgunlock-standalone.dll"
  DEPENDS ReShade
  VERBATIM)
