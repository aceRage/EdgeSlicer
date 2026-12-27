get_filename_component(_TEST_NAME ${CMAKE_CURRENT_LIST_DIR} NAME)
add_executable(${_TEST_NAME}_tests 
	${_TEST_NAME}_tests.cpp
	test_data.cpp
	test_data.hpp
	test_extrusion_entity.cpp
	test_extrusion_processor.cpp
	test_height_slowdown.cpp
	test_infill_retraction_mode.cpp
	test_infill_vibration.cpp
	test_overhang_overrides.cpp
	test_overhang_ramp.cpp
	test_fill.cpp
	test_lightning_regions.cpp
	test_octree_regions.cpp
	test_infill_nozzle_width.cpp
	test_narrow_solid_infill.cpp
	test_flow.cpp
	test_small_area_infill_flow_compensation.cpp
	test_gcode.cpp
	test_cooling.cpp
	test_filament_max_print_speed.cpp
	test_adaptive_flow_table_gcode.cpp
	test_max_flow_test_gcode.cpp
	test_layer_time_smoothing_custom_gcode.cpp
	test_bambu_cooling.cpp
	test_mass_limited_acceleration.cpp
	test_min_layer_time_pause.cpp
	test_fine_detail_print.cpp
	test_thin_feature_notice.cpp
	test_cost_breakdown.cpp
	test_cost_overrides_slice.cpp
	test_multicolour_visual_only.cpp
	test_height_colour_pattern_slice.cpp
	test_layer_range_slice.cpp
	test_cost_pricing_slice.cpp
	test_gcodeprocessor.cpp
	test_gcode_timing.cpp
	test_gcodeprocessor_times.cpp
	test_gcodewriter.cpp
	test_avoid_crossing_perimeters.cpp
	test_avoid_crossing_walls.cpp
	test_input_shaping.cpp
	test_calib_gcode.cpp
	test_temp_retract_grid.cpp
	test_image_row_preview.cpp
	test_image_row_walls.cpp
	test_image_row_p5a.cpp
	test_image_row_p5b.cpp
	test_model.cpp
	test_print.cpp
	test_slicing_pipeline_hook.cpp
	$<$<BOOL:${EDGE_PYTHON_PLUGINS}>:test_lifecycle_fire_sites.cpp>
	test_custom_gcode_placeholders.cpp
	test_exclude_object_tolerance.cpp
	test_gcode_file_header.cpp
	test_tower_labels_and_order.cpp
	test_tool_change_skip_block.cpp
	test_toolchange_restart_extra.cpp
	test_small_print_options.cpp
	test_locked_zag_width_validation.cpp
	test_preload_validate.cpp
	test_printgcode.cpp
	test_h2c_timelapse_placement.cpp
	test_h2c_tower_wait_pos.cpp
	test_flush_by_nozzle_held.cpp
	test_extruder_reach_gcode.cpp
	test_tower_only_flush.cpp
	test_wipe_tower_data.cpp
	test_object_prime_towers.cpp
	test_u1_multiace.cpp
	test_u1_tower_precool.cpp
	test_nozzle_process_gcode.cpp
	test_tool_slots_gcode.cpp
	test_nozzle_widths_gcode.cpp
	test_h2d_nozzle_size_guard.cpp
	test_adaptive_layer_merge_live.cpp
	test_adaptive_layer_merge_support.cpp
	test_nozzle_override_gcode.cpp
	test_nozzle_tool_process_gcode.cpp
	test_nozzle_rack_slots_gcode.cpp
	test_h2c_rack_pins_by_object.cpp
	test_nozzle_layer_height_gcode.cpp
	test_mixed_width_tower.cpp
	test_bbs_tower_ramming.cpp
	test_bambu_purge_mode.cpp
	test_bbs_tower_h3c_parity.cpp
	test_bbs_tower_leftovers.cpp
	test_alm_tower.cpp
	test_mixed_sublayer_slice.cpp
	test_mixed_feature_filaments.cpp
	test_bs29_keys.cpp
	test_polyholes.cpp
	test_precise_z_height.cpp
	test_printobject.cpp
	test_spiral_vase_bottom.cpp
	test_spiral_vase.cpp
	test_second_internal_bridge.cpp
	test_skirt_brim.cpp
	test_brim_skirt_reach.cpp
	test_brim_filament.cpp
	test_object_filament_overrides.cpp
	test_object_filament_overrides_skip.cpp
	test_painted_vase.cpp
	test_support_material.cpp
	test_support_reach.cpp
	test_filament_map_decision.cpp
	test_support_overhang_highlight.cpp
	test_tree_support_fixes.cpp
	test_support_groups.cpp
	test_support_interlock.cpp
	test_support_interface_temperature.cpp
	test_over_support_surfaces.cpp
	test_fuzzy_skin_overhangs.cpp
	test_fuzzy_skin_zero_distance.cpp
	test_offset_layers.cpp
	test_curved_tops.cpp
	test_surface_filaments.cpp
	test_paint_outer_wall.cpp
	test_feature_filament_parts.cpp
	test_overlap_carving.cpp
	test_perimeters.cpp
	test_first_layer_infill_first.cpp
	test_resin_wells.cpp
	test_counterbore_bridging.cpp
	test_extra_perimeters.cpp
	test_seam_position.cpp
	test_seam_overhang_outer.cpp
	test_seam_placer.cpp
	test_seam_part_joints.cpp
	test_seam_autopaint.cpp
	test_scarf_seam.cpp
	test_slice_bake.cpp
	test_status_callback_race.cpp
	test_modifier_effect.cpp
	test_tree_support_determinism.cpp
	test_slicing_thread_cap.cpp
	test_low_ram_release.cpp
	test_post_process_after_slicing.cpp
	test_tree_support.cpp
	test_tree_support_path_anchors.cpp
	test_organic_foot_gap.cpp
	test_organic_group_interface.cpp
	test_ooze_prevention_bambu.cpp
	test_support_overlap_check.cpp
	test_support_interface.cpp
	test_support_patterns.cpp
	test_stabilizers.cpp
	test_stabilizer_bake.cpp
	test_stabilizers_v2.cpp
	test_stabilizers_without_supports.cpp
	test_support_fins.cpp
	test_support_anchors.cpp
	test_brim_fins.cpp
	test_object_anchors_fins.cpp
	test_brim_fin_bake.cpp
	test_fin_bake.cpp
	test_fin_walls.cpp
	test_fin_walls_bake.cpp
	test_stabilizer_ribs.cpp
	test_fdm_hollowing.cpp
	test_empty_first_layer_warning.cpp
	test_floating_object.cpp
	test_extra_bridge_layer_determinism.cpp
	test_bridge_controls.cpp
	test_bridge_anchor.cpp
	test_bridge_pattern.cpp
	test_first_filament_toolchange.cpp
	test_start_gcode_nozzle_wait.cpp
	test_bed_leveling_tool_gcode.cpp
	test_ironing_overrides.cpp
	test_bed_temperature.cpp
	test_chamber_temperature.cpp
	test_texture_displacement.cpp
	test_trianglemesh.cpp
	test_wipe.cpp
	test_wipe_tower.cpp
	test_zero_nozzle_temperature.cpp
	test_object_temperature_by_object.cpp
	test_mixed_layer_height_tower.cpp
	test_wipe_tower2_blocks.cpp
	test_region_print_order.cpp
	test_adaptive_pa.cpp
	test_tool_ordering.cpp
	test_semm_flush_order.cpp
	test_adaptive_pressure_advance.cpp
	test_cooling_filter_gcode.cpp
	test_tool_part_fans.cpp
	test_print_modes.cpp
	test_adaptive_volumetric_speed.cpp
	test_extruder_variant_arrays.cpp
	test_filament_map_roundtrip.cpp
	test_filament_map_bounds.cpp
	test_core_guards.cpp
	test_layer_time_smoothing_filament.cpp
	test_layer_time_spread_gcode.cpp
	test_consistent_layer_time.cpp
	test_consistent_layer_time_infill.cpp
	test_convex_hull_cache.cpp
	test_consistent_layer_time_dip.cpp
	)
# libslic3r_cgal links CGAL privately, so the GMP/MPFR libraries are needed at link time.
# They are not propagated to this test target; find them under the deps prefix or the
# system paths, and only add them when found to avoid linking a NOTFOUND placeholder.
find_library(GMP_LIB  NAMES libgmp-10  gmp  PATHS "${CMAKE_PREFIX_PATH}/lib")
find_library(MPFR_LIB NAMES libmpfr-4 mpfr PATHS "${CMAKE_PREFIX_PATH}/lib")
if (GMP_LIB AND MPFR_LIB)
    target_link_libraries(${_TEST_NAME}_tests test_common libslic3r OpenSSL::Crypto ${GMP_LIB} ${MPFR_LIB})
else()
    target_link_libraries(${_TEST_NAME}_tests test_common libslic3r OpenSSL::Crypto)
endif()
if (WIN32)
    target_link_libraries(${_TEST_NAME}_tests bcrypt.lib)
endif()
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
# add_test(${_TEST_NAME}_tests ${_TEST_NAME}_tests ${CATCH_EXTRA_ARGS})
