get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests
    ${_TEST_NAME}_tests_main.cpp
    printhost_devices_tests.cpp
    agent_test_mode_http_tests.cpp
    mcp_ui_refs_tests.cpp
    mcp_imgui_record_tests.cpp
    mcp_setting_rules_tests.cpp
    message_dialog_style_tests.cpp
    mcp_reach_tools_tests.cpp
    flush_volumes_by_colour_tests.cpp
    mcp_settings_pages_tests.cpp
    mcp_canvas_tools_tests.cpp
    mcp_preview_tools_tests.cpp
    mcp_layer_shape_tests.cpp
    mcp_problem_tools_tests.cpp
    mcp_held_tests.cpp
    mcp_web_tools_tests.cpp
    post_processor_tests.cpp
    creality_discovery_tests.cpp
    qidi_send_policy_tests.cpp
    slot_send_policy_tests.cpp
    printhost_error_tests.cpp
    print_host_secrets_tests.cpp
    snapmaker_unload_tests.cpp
    u1_device_page_tests.cpp
    u1_send_mapping_tests.cpp
    u1_by_ip_tests.cpp
    u1_page_tests.cpp
    u1_lan_send_tests.cpp
    u1_printers_tests.cpp
    u1_account_tests.cpp
    u1_account_send_tests.cpp
    u1_device_tab_tests.cpp
    mqtt_wire_tests.cpp
    snapmaker_probe_tests.cpp
    wizard_networking_tests.cpp
    print_host_sending_tests.cpp
    plugin_guard_tests.cpp
    discord_presence_tests.cpp
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_lifecycle.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_install.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_dependency_lock.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_resource_texture_long_path.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_config.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_json_depth.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_ultranet_isolation.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_host_api.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_capability_config.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_status.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_sort.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_scripts.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_audit.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_permission_validation.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_trust.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_capabilities_in_use.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_slicing_pipeline_config.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_slicing_pipeline_phase6.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_ipc.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_sandbox.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_unconfined_um0.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_unconfined.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_unconfined_um2.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_unconfined_packages.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h1.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h2.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h3.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h4.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h5.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_h7.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_landing_mediums.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_import_helper.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_send_events.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_ui_bridge.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_runtime_fixes.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_network_hosts.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_layer_api.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_host_app_rpc.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_picker_pages.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_page_tabs.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_open_shim.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_handoff.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_preset_writes.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_lan_access.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_localhost_relay.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_config_ui.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_import_staging.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_import_api.cpp>
    $<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_plugin_import_retention.cpp>
    camera_module_tests.cpp
    plugin_load_diagnostics_tests.cpp
    device_model_code_tests.cpp
    login_useragent_tests.cpp
    hub_home_tests.cpp
    hub_mosaic_tests.cpp
    hub_handover_tests.cpp
    private_hub_tests.cpp
    hub_quit_tests.cpp
    hub_pairing_tests.cpp
    web_load_retry_tests.cpp
    webview2_args_tests.cpp
    webview2_userdata_tests.cpp
    webview_pending_load_tests.cpp
    device_page_load_tests.cpp
    flutter_web_bundle_tests.cpp
    home_tab_tests.cpp
    home_plugins_tests.cpp
    main_tabs_tests.cpp
    tab_visibility_tests.cpp
    project_sessions_tests.cpp
    theme_pack_tests.cpp
    account_providers_tests.cpp
    library_index_tests.cpp
    vendor_connector_tests.cpp
    ascii_ctype_tests.cpp
    test_small_area_infill_flow_compensation.cpp
    test_hint_notification.cpp
    vault_provider_tests.cpp
    vendor_csv_split_tests.cpp
    step_mesh_tests.cpp
    http_body_redirect_tests.cpp
    snapmaker_silent_login_tests.cpp
    bambu_sync_policy_tests.cpp
    bambu_cloud_watch_tests.cpp
    hub_job_thumbnail_tests.cpp
    preset_sync_policy_tests.cpp
    ff_diagnostics_tests.cpp
    elegoo_canvas_tests.cpp
    elegoo_start_print_tests.cpp
    elegoo_canvas_mapping_tests.cpp
    elegoo_cc2_tests.cpp
    elegoo_cc2_monitor_tests.cpp
    third_party_filament_map_tests.cpp
    elegoo_sdcp_tests.cpp
    elegoo_upload_error_tests.cpp
    emulator_e2e_tests.cpp
    elegoo_camera_tests.cpp
    splash_animation_tests.cpp
    remote_events_tests.cpp
    remote_hub_tests.cpp
    hub_event_dedupe_tests.cpp
    reprint_hosts_tests.cpp
    reprint_printer_names_tests.cpp
    bambu_reprint_tests.cpp
    shutdown_gate_tests.cpp
    hosted_push_tests.cpp
    app_push_levels_tests.cpp
    push_privacy_tests.cpp
    live_activity_push_tests.cpp
    flashforge_tests.cpp
    mqtt_reconnect_tests.cpp
    mqtt_log_redact_tests.cpp
    mqtt_teardown_tests.cpp
    mqtt_connect_refused_tests.cpp
    first_request_gate_tests.cpp
    lan_access_code_watch_tests.cpp
    popup_row_icons_tests.cpp
    popup_device_sort_tests.cpp
    bind_list_refresh_tests.cpp
    ssdp_connect_type_tests.cpp
    bambu_net_info_tests.cpp
    dock_width_settle_tests.cpp
    http_empty_post_tests.cpp
    http_tls_policy_tests.cpp
    hub_addresses_tests.cpp
    tailscale_cli_tests.cpp
    hub_platform_tests.cpp
    update_feed_tests.cpp
    paint_cli_tests.cpp
    hms_lookup_tests.cpp
    hms_actions_tests.cpp
    remote_error_actions_tests.cpp
    plate_focus_hide_tests.cpp
    dialog_work_area_tests.cpp
    window_aspect_tests.cpp
    gizmo_volume_refs_tests.cpp
    gizmo_rectangle_selection_tests.cpp
    gizmo_view_size_tests.cpp
    camera_projection_type_tests.cpp
    plate_print_slots_tests.cpp
    plate_cut_membership_tests.cpp
    plate_duplicate_tests.cpp
    plate_custom_gcode_remap_tests.cpp
    plate_tower_first_slice_tests.cpp
    preset_mirror_tests.cpp
    preset_mirror_skip_tests.cpp
    vendor_install_stamp_tests.cpp
    plate_recentre_tests.cpp
    plate_arrange_overflow_tests.cpp
    bed_texture_pool_tests.cpp
    bambu_config_compat_tests.cpp
    preset_quarantine_tests.cpp
    test_flow_variant_edit.cpp
    test_extruder_sync.cpp
    change_opt_value_tests.cpp
    test_config_value_formatter.cpp
    option_group_line_tests.cpp
    test_field_number_text.cpp
    layer_range_edit_tests.cpp
    bed_shape_check_tests.cpp
    app_update_check_tests.cpp
    bambu_studio_launcher_tests.cpp
    bambu_connect_tests.cpp
    bambu_connect_status_tests.cpp
    blender_launcher_tests.cpp
    freecad_launcher_tests.cpp
    instance_routing_tests.cpp
    startup_wizard_tests.cpp
    page_server_security_tests.cpp
    login_result_page_tests.cpp
    sentry_scrub_tests.cpp
    log_export_tests.cpp
    local_minidump_tests.cpp
    login_diagnostics_tests.cpp
    login_ticket_gate_tests.cpp
    stream_page_icon_tests.cpp
    dual_nozzle_layout_tests.cpp
    nozzle_temp_rows_tests.cpp
    tool_temp_layout_tests.cpp
    nozzle_info_tests.cpp
    device_controls_tests.cpp
    bambu_rack_temps_tests.cpp
    bambu_fans_tests.cpp
    bambu_ams_report_tests.cpp
    bambu_spool_holder_mapping_tests.cpp
    calibration_button_tests.cpp
    printer_timelapse_tests.cpp
    skip_objects_tests.cpp
    skip_objects_desk_tests.cpp
    skip_objects_fetch_tests.cpp
    pretend_printer_tests.cpp
    skip_objects_sample_tests.cpp
    chamber_lights_tests.cpp
    filament_commands_tests.cpp
    ams_dual_layout_tests.cpp
    gizmo_selection_object_tests.cpp
    right_up_select_tests.cpp
    selected_single_instance_tests.cpp
    gizmo_clipper_radius_tests.cpp
    emboss_picking_tests.cpp
    svg_import_routing_tests.cpp
    emboss_free_transform_tests.cpp
    dark_mode_background_tests.cpp
    labeled_static_box_tests.cpp
    sizer_windows_tests.cpp
    job_worker_tests.cpp
    selection_local_displacement_tests.cpp
    # After the other wx-window tests: it starts a plain wxApp when none is up, and the tests
    # that run before it (hms_lookup_tests) call wxGetApp() whenever an app exists.
    theme_live_tests.cpp
    settings_page_strip_tests.cpp
    tab_wrap_tests.cpp
    text_size_tests.cpp
    tab_rail_tests.cpp
    bambu_send_diagnosis_tests.cpp
    birdseye_camera_tests.cpp
    ams_match_tests.cpp
    win_firewall_tests.cpp
    bambu_setup_notice_tests.cpp
    saved_printers_tests.cpp
    ff_printer_sources_tests.cpp
    ff_device_pid_tests.cpp
    emboss_font_search_tests.cpp
    imgui_font_ranges_tests.cpp
    imgui_tooltip_utf8_tests.cpp
    imgui_decimal_separator_tests.cpp
    custom_gcode_field_tests.cpp
    plate_buttons_tests.cpp
    emboss_style_preview_tests.cpp
    printers_monitor_tests.cpp
    profile_description_tests.cpp
    worklist_tests.cpp
    worklist_store_tests.cpp
    worklist_page_tests.cpp
    worklist_add_tests.cpp
    worklist_dispatch_tests.cpp
    worklist_compat_tests.cpp
    worklist_auto_tests.cpp
    worklist_cc1_tests.cpp
    worklist_bambu_tests.cpp
    worklist_phone_tests.cpp
    worklist_dispatcher_tests.cpp
    snapmaker_cloud_route_tests.cpp
    moonraker_progress_tests.cpp
    printer_storage_tests.cpp
    elegoo_sdcp_files_tests.cpp
    u1_local_first_tests.cpp
    u1_moonraker_probe_tests.cpp
    u1_ws_route_tests.cpp
    status_resubscribe_tests.cpp
    camera_monitor_gate_tests.cpp
    multiace_send_tests.cpp
    multiace_loadout_tests.cpp
    multiace_device_tests.cpp
    multiace_fake_server_tests.cpp
    # Hidden GLFW window + forward-compatible 3.3 core context; skips itself where none can be made.
    gl_core_profile_tests.cpp
    libvgcode_input_tests.cpp
    layer_height_check_tests.cpp
    test_texture_island_view.cpp
    bind_detect_guard_tests.cpp
    ams_filament_order_tests.cpp
    favorite_filaments_tests.cpp
    teardown_join_tests.cpp
    slice_v1_tests.cpp
    paint_v1_tests.cpp
    mixed_sublayer_ui_tests.cpp
    flushing_volumes_dialog_tests.cpp
    streamer_mode_tests.cpp
    selection_highlight_style_tests.cpp
    ui_color_set_tests.cpp
    # The crash-report scrubber is plain C++ with no library of its own; the test compiles
    # the very file the app does.
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/sentry_wrapper/SentryScrub.cpp
    )

# The watcher's transition rule lives in libslic3r_gui, and reaching it pulls GUI_App and the
# handful of translation units next to it that call the crash-reporter and version wrappers. Those
# wrappers are compiled straight into the app targets rather than into a library (src/CMakeLists.txt
# does the same), so the test executable has to carry the same files or it cannot link. The
# Sentry SDK itself comes with libslic3r_gui (SLIC3R_SENTRY and sentry::sentry are PUBLIC there).
# Linux needs the same objects once GUI_App is rebuilt (EDGE_PYTHON_PLUGINS rebuilds it).
target_sources(${_TEST_NAME}_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/sentry_wrapper/SentryWrapper.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/bury_cfg/bury_point.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../src/common_func/common_func.cpp
    )
if (WIN32)
    target_sources(${_TEST_NAME}_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/dev-utils/BaseException.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/dev-utils/StackWalker.cpp
        )
    target_compile_definitions(${_TEST_NAME}_tests PRIVATE BURY_EXPORTS)
elseif (APPLE)
    # common_func.cpp reads the machine's network interfaces through IOKit, as the app does.
    target_link_libraries(${_TEST_NAME}_tests "-framework IOKit" "-framework CoreFoundation")
endif ()

target_link_libraries(${_TEST_NAME}_tests test_common libslic3r_gui libslic3r)
if (EDGE_PYTHON_PLUGINS)
    target_link_libraries(${_TEST_NAME}_tests pybind11::embed)
    if (APPLE)
        target_link_options(${_TEST_NAME}_tests PRIVATE "LINKER:-rpath,@executable_path/python/lib")
    elseif (UNIX AND NOT WIN32)
        set_property(TARGET ${_TEST_NAME}_tests APPEND PROPERTY BUILD_RPATH "$ORIGIN/python/lib")
    endif ()
    add_executable(fake-plugin-host fake_plugin_host.cpp)
    add_dependencies(${_TEST_NAME}_tests edge-plugin-host fake-plugin-host)
    # Do not use $<TARGET_FILE_DIR:slic3rutils_tests> from other targets: that genex
    # adds a reverse dependency and cycles with add_dependencies(tests helper).
    if (CMAKE_CONFIGURATION_TYPES)
        set(_tests_bin_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
    else ()
        set(_tests_bin_dir "${CMAKE_CURRENT_BINARY_DIR}")
    endif ()
    # edge-plugin-host is defined in src/slic3r/; CMake forbids POST_BUILD from here.
    add_custom_target(copy-edge-plugin-host-for-tests
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_tests_bin_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:edge-plugin-host>"
            "${_tests_bin_dir}/$<TARGET_FILE_NAME:edge-plugin-host>"
        DEPENDS edge-plugin-host
        COMMENT "Copying edge-plugin-host for plugin tests"
        VERBATIM)
    add_dependencies(${_TEST_NAME}_tests copy-edge-plugin-host-for-tests)
    add_custom_command(TARGET fake-plugin-host POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_tests_bin_dir}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fake-plugin-host>"
            "${_tests_bin_dir}/$<TARGET_FILE_NAME:fake-plugin-host>"
        COMMENT "Copying fake-plugin-host for spawn fail-fast tests"
        VERBATIM)
    add_custom_command(TARGET ${_TEST_NAME}_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:edge-plugin-host>"
            "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/$<TARGET_FILE_NAME:edge-plugin-host>"
        COMMENT "Copying edge-plugin-host for plugin tests"
        VERBATIM)
    add_custom_command(TARGET ${_TEST_NAME}_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:fake-plugin-host>"
            "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/$<TARGET_FILE_NAME:fake-plugin-host>"
        COMMENT "Copying fake-plugin-host for spawn fail-fast tests"
        VERBATIM)
    add_custom_command(TARGET ${_TEST_NAME}_tests POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E rm -rf "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/python"
        COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_PREFIX_PATH}/libpython" "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/python"
        COMMENT "Copying bundled Python runtime for plugin tests"
        VERBATIM)
    if (WIN32)
        add_custom_command(TARGET ${_TEST_NAME}_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_PREFIX_PATH}/libpython/python${_bundled_python_abi}.dll"
                "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>"
            VERBATIM)
    endif ()
    if (ORCA_BUNDLED_UV_EXECUTABLE)
        add_custom_command(TARGET ${_TEST_NAME}_tests POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/tools/uv"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${ORCA_BUNDLED_UV_EXECUTABLE}"
                "$<TARGET_FILE_DIR:${_TEST_NAME}_tests>/tools/uv/${ORCA_BUNDLED_UV_FILENAME}"
            COMMENT "Copying bundled uv for plugin tests"
            VERBATIM)
    endif ()
endif ()
target_include_directories(${_TEST_NAME}_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
if (MSVC)
    target_link_libraries(${_TEST_NAME}_tests Setupapi.lib Advapi32.lib)
endif ()

# hms_lookup_tests.cpp includes slic3r/GUI/HMS.hpp, which pulls GUI_App.hpp and so the wxWidgets
# headers. Every other test in this suite uses a header that does not, which is why this suite
# never needed the wx include path before. wx/platform.h reaches for wx/setup.h, which on MSVC
# lives in <prefix>/include/msvc rather than <prefix>/include, and only wxWidgets_USE_FILE adds it.
# find_package(wxWidgets) runs in src/, whose variables do not reach this sibling directory, so it
# is repeated here - it is cached, so this costs nothing.
find_package(wxWidgets 3.1 QUIET COMPONENTS stc html adv gl core base webview aui net media)
if (wxWidgets_FOUND)
    # Set on the target, not through wxWidgets_USE_FILE: that one calls include_directories(),
    # which only affects targets created after it, and this target already exists above.
    target_include_directories(${_TEST_NAME}_tests PRIVATE ${wxWidgets_INCLUDE_DIRS})
    target_compile_definitions(${_TEST_NAME}_tests PRIVATE ${wxWidgets_DEFINITIONS})
endif ()
# SLIC3R_TEST_RESOURCES_DIR (the shipped resources/), SLICE_V1_FIXTURES_DIR and PAINT_V1_FIXTURES_DIR
# (the JSON fixtures next to slice_v1_tests.cpp / paint_v1_tests.cpp) come from tests/edge_test_paths.hpp
# through test_common, not from -D values: see tests/CMakeLists.txt.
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

catch_discover_tests(${_TEST_NAME}_tests TEST_PREFIX "${_TEST_NAME}: ")

# Native curve interaction tests (Orca #15603).
add_subdirectory(curve_editor_gui)
# add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests "${CATCH_EXTRA_ARGS} exclude:[NotWorking]")

# ASan helpers are multi-gigabyte; skip the install copy on those builds.
if (EDGE_PYTHON_PLUGINS AND NOT WIN32)
    add_test(NAME macos_seatbelt_sdk_syntax
        COMMAND bash "${CMAKE_SOURCE_DIR}/scripts/check_macos_sandbox_sdk.sh")
    set_tests_properties(macos_seatbelt_sdk_syntax PROPERTIES
        TIMEOUT 60
        LABELS "PluginSandbox")
endif ()

if (EDGE_PYTHON_PLUGINS AND UNIX AND NOT APPLE AND NOT SLIC3R_ASAN)
    if (NOT CMAKE_INSTALL_BINDIR)
        set(CMAKE_INSTALL_BINDIR bin)
    endif ()
    add_test(NAME plugin_host_install_rpath
        COMMAND ${CMAKE_COMMAND}
            -DCMAKE_COMMAND=${CMAKE_COMMAND}
            -DBUILD_DIR=${CMAKE_BINARY_DIR}
            -DBINDIR=${CMAKE_INSTALL_BINDIR}
            -DCONFIG=$<CONFIG>
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_plugin_host_install.cmake)
    set_tests_properties(plugin_host_install_rpath PROPERTIES
        TIMEOUT 180
        LABELS "PluginIpc")
endif ()
