# Build the same DXBC for the product and the standalone SceneFeed fixtures.
# Keep object files in the build tree for byte-for-byte delivery checks.
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
# MFG Unlock: the fxc the rest of the build already found (XEMFG_FXC).
get_filename_component(_sdk "${XEMFG_FXC}" DIRECTORY)
if(NOT EXISTS "${_sdk}/fxc.exe" OR NOT EXISTS "${_sdk}/d3dcompiler_47.dll")
    message(FATAL_ERROR "The scene feed needs fxc.exe and d3dcompiler_47.dll from an x64 Windows SDK: ${_sdk}")
endif()

set(_src "${CMAKE_CURRENT_LIST_DIR}/shaders")
set(SCENEFEED_DXBC_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/scene_feed_dxbc")
set(_inputs "${_src}/compose_layout.hlsli")
set(_outputs "${SCENEFEED_DXBC_DIR}/manifest.json")
foreach(group camera compose depth layers seed show stretch taa view)
    list(APPEND _inputs "${_src}/${group}.hlsl")
    list(APPEND _outputs "${SCENEFEED_DXBC_DIR}/${group}.h")
endforeach()
add_custom_command(OUTPUT ${_outputs}
    COMMAND "${Python3_EXECUTABLE}" "${_src}/build_shaders.py" "${_sdk}/fxc.exe" "${SCENEFEED_DXBC_DIR}"
    DEPENDS ${_inputs} "${_src}/build_shaders.py" "${_sdk}/fxc.exe" "${_sdk}/d3dcompiler_47.dll"
    COMMENT "Compiling SceneFeed Shader Model 5 bytecode"
    VERBATIM)
add_custom_target(SceneFeedShaders DEPENDS ${_outputs})
function(scenefeed_use_shaders target)
    add_dependencies("${target}" SceneFeedShaders)
    target_include_directories("${target}" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
endfunction()
