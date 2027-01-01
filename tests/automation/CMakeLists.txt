get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)

# The automation core's suite (OrcaSlicer #17819). It links libslic3r_automation and nothing of libslic3r_gui, so
# it builds without wxWidgets and the embedded Python, and a core unit that calls into the GUI library fails to
# link here.
# Edge: Catch2 v2 with our own main (catch_main.hpp, which carries the per-case watchdog). Upstream's
# test_mcp_replay_summary.cpp and test_mcp_setup.cpp are not ported: their units are not (see
# src/libslic3r_automation/CMakeLists.txt).
add_executable(${_TEST_NAME}_tests
    ${_TEST_NAME}_tests.cpp
    automation_test_utils.hpp
    test_agent_test_mode.cpp
    test_command_catalog.cpp
    test_edge_mcp.cpp
    test_mcp_request_gate.cpp
    test_poll_until.cpp
    test_mcp_setting_rules.cpp
    test_mcp_gcode_text.cpp
    test_mcp_layer_command_rules.cpp
    test_mcp_canvas_rules.cpp
    test_mcp_key_rules.cpp
    test_mcp_core.cpp
    test_mcp_http.cpp
    test_mcp_file_rules.cpp
    test_mcp_inbox.cpp
    test_mcp_local_file.cpp
    test_mcp_image.cpp
    test_mcp_paths.cpp
    test_mcp_picker_rules.cpp
    test_mcp_protocol.cpp
    test_mcp_reach.cpp
    test_mcp_replay.cpp
    test_plate_problems.cpp
    test_run_status.cpp
    test_mcp_token.cpp
    test_objectlist_exit_unbind.cpp
    test_custom_view_keys.cpp
    )

target_link_libraries(${_TEST_NAME}_tests test_common libslic3r_automation libslic3r)
target_include_directories(${_TEST_NAME}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
# The D15 test reads the sources: no call site may open a browser or another program past the wrapper.
target_compile_definitions(${_TEST_NAME}_tests PRIVATE EDGE_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

set_property(TARGET ${_TEST_NAME}_tests PROPERTY FOLDER "tests")

if (WIN32)
    if ("${CMAKE_BUILD_TYPE}" STREQUAL "Debug")
    Snapmaker_Orca_copy_dlls(COPY_DLLS "Debug" "d" output_dlls_Debug)
    elseif("${CMAKE_BUILD_TYPE}" STREQUAL "RelWithDebInfo")
    Snapmaker_Orca_copy_dlls(COPY_DLLS "RelWithDebInfo" "" output_dlls_Release)
    else()
    Snapmaker_Orca_copy_dlls(COPY_DLLS "Release" "" output_dlls_Release)
    endif()
endif()

add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests ${CATCH_EXTRA_ARGS})
