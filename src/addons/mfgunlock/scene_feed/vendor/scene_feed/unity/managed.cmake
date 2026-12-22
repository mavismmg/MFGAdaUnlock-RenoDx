# Only SceneFeed.Urp.dll is embedded. The four reference assemblies never
# leave this target's generated directory. No game SDK or runtime compiler.
set(_urp_src "${CMAKE_CURRENT_LIST_DIR}")
set(_urp_dir "${CMAKE_CURRENT_BINARY_DIR}/generated/scene_feed_urp")
file(TO_CMAKE_PATH "$ENV{SystemRoot}/Microsoft.NET/Framework64/v4.0.30319" _clr)
set(_csc "${_clr}/csc.exe")
set(_inputs "${_csc}" "${_clr}/mscorlib.dll" "${_urp_src}/build_urp.py"
    "${_urp_src}/CoreContract.cs" "${_urp_src}/CanvasContract.cs"
    "${_urp_src}/RenderCoreContract.cs" "${_urp_src}/UniversalContract.cs" "${_urp_src}/UrpEvents.cs")
if(TARGET mfgunlock_scene_feed)
    add_custom_command(OUTPUT "${_urp_dir}/urp_payload.h" "${_urp_dir}/SceneFeed.Urp.dll"
        COMMAND "${Python3_EXECUTABLE}" "${_urp_src}/build_urp.py" "${_csc}" "${_urp_dir}"
        DEPENDS ${_inputs} COMMENT "Embedding Unity URP camera support" VERBATIM)
    add_custom_target(SceneFeedUrp DEPENDS "${_urp_dir}/urp_payload.h" "${_urp_dir}/SceneFeed.Urp.dll")
    add_dependencies(mfgunlock_scene_feed SceneFeedUrp)
    target_compile_definitions(mfgunlock_scene_feed PRIVATE SCENEFEED_URP_PAYLOAD=1)
else()
    set(SCENEFEED_URP_PAYLOAD_FILE "" CACHE FILEPATH "Test the actual managed payload from a native build")
    set(_fixture "${CMAKE_CURRENT_SOURCE_DIR}/UrpTests.cs")
    add_custom_command(OUTPUT "${_urp_dir}/references/UrpTests.exe"
        COMMAND "${Python3_EXECUTABLE}" "${_urp_src}/build_urp.py" "${_csc}" "${_urp_dir}"
            "${_fixture}" "${SCENEFEED_URP_PAYLOAD_FILE}"
        DEPENDS ${_inputs} "${_fixture}" ${SCENEFEED_URP_PAYLOAD_FILE}
        COMMENT "Compiling URP input and canvas fixtures" VERBATIM)
    add_custom_target(SceneFeedUrpManaged ALL DEPENDS "${_urp_dir}/references/UrpTests.exe")
    add_dependencies(SceneFeed_unity_urp_tests SceneFeedUrpManaged)
    add_test(NAME scenefeed-unity-managed COMMAND "${_urp_dir}/references/UrpTests.exe")
endif()
