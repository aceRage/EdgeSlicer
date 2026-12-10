# EdgeSlicer specific CMake.
#
# Google Draco 1.5.7 (Apache-2.0), the mesh compression library behind .drc files; read and written
# by src/libslic3r/Format/DRC.cpp. OrcaSlicer builds it in deps/ (OrcaSlicer #10681). It is vendored
# here in deps_src/ instead, so that no developer machine or CI runner has to rebuild the whole
# dependency tree for it. See README.md for what was taken from the release and how to update it.

cmake_minimum_required(VERSION 3.13)
project(draco)

add_library(draco STATIC
    draco/attributes/attribute_octahedron_transform.cc
    draco/attributes/attribute_quantization_transform.cc
    draco/attributes/attribute_transform.cc
    draco/attributes/geometry_attribute.cc
    draco/attributes/point_attribute.cc
    draco/compression/attributes/attributes_decoder.cc
    draco/compression/attributes/attributes_encoder.cc
    draco/compression/attributes/kd_tree_attributes_decoder.cc
    draco/compression/attributes/kd_tree_attributes_encoder.cc
    draco/compression/attributes/prediction_schemes/prediction_scheme_encoder_factory.cc
    draco/compression/attributes/sequential_attribute_decoder.cc
    draco/compression/attributes/sequential_attribute_decoders_controller.cc
    draco/compression/attributes/sequential_attribute_encoder.cc
    draco/compression/attributes/sequential_attribute_encoders_controller.cc
    draco/compression/attributes/sequential_integer_attribute_decoder.cc
    draco/compression/attributes/sequential_integer_attribute_encoder.cc
    draco/compression/attributes/sequential_normal_attribute_decoder.cc
    draco/compression/attributes/sequential_normal_attribute_encoder.cc
    draco/compression/attributes/sequential_quantization_attribute_decoder.cc
    draco/compression/attributes/sequential_quantization_attribute_encoder.cc
    draco/compression/bit_coders/adaptive_rans_bit_decoder.cc
    draco/compression/bit_coders/adaptive_rans_bit_encoder.cc
    draco/compression/bit_coders/direct_bit_decoder.cc
    draco/compression/bit_coders/direct_bit_encoder.cc
    draco/compression/bit_coders/rans_bit_decoder.cc
    draco/compression/bit_coders/rans_bit_encoder.cc
    draco/compression/bit_coders/symbol_bit_decoder.cc
    draco/compression/bit_coders/symbol_bit_encoder.cc
    draco/compression/decode.cc
    draco/compression/draco_compression_options.cc
    draco/compression/encode.cc
    draco/compression/entropy/shannon_entropy.cc
    draco/compression/entropy/symbol_decoding.cc
    draco/compression/entropy/symbol_encoding.cc
    draco/compression/expert_encode.cc
    draco/compression/mesh/mesh_decoder.cc
    draco/compression/mesh/mesh_edgebreaker_decoder.cc
    draco/compression/mesh/mesh_edgebreaker_decoder_impl.cc
    draco/compression/mesh/mesh_edgebreaker_encoder.cc
    draco/compression/mesh/mesh_edgebreaker_encoder_impl.cc
    draco/compression/mesh/mesh_encoder.cc
    draco/compression/mesh/mesh_sequential_decoder.cc
    draco/compression/mesh/mesh_sequential_encoder.cc
    draco/compression/point_cloud/algorithms/dynamic_integer_points_kd_tree_decoder.cc
    draco/compression/point_cloud/algorithms/dynamic_integer_points_kd_tree_encoder.cc
    draco/compression/point_cloud/algorithms/float_points_tree_decoder.cc
    draco/compression/point_cloud/algorithms/float_points_tree_encoder.cc
    draco/compression/point_cloud/algorithms/integer_points_kd_tree_decoder.cc
    draco/compression/point_cloud/algorithms/integer_points_kd_tree_encoder.cc
    draco/compression/point_cloud/point_cloud_decoder.cc
    draco/compression/point_cloud/point_cloud_encoder.cc
    draco/compression/point_cloud/point_cloud_kd_tree_decoder.cc
    draco/compression/point_cloud/point_cloud_kd_tree_encoder.cc
    draco/compression/point_cloud/point_cloud_sequential_decoder.cc
    draco/compression/point_cloud/point_cloud_sequential_encoder.cc
    draco/core/bit_utils.cc
    draco/core/bounding_box.cc
    draco/core/cycle_timer.cc
    draco/core/data_buffer.cc
    draco/core/decoder_buffer.cc
    draco/core/divide.cc
    draco/core/draco_types.cc
    draco/core/encoder_buffer.cc
    draco/core/hash_utils.cc
    draco/core/options.cc
    draco/core/quantization_utils.cc
    draco/core/status.cc
    draco/mesh/corner_table.cc
    draco/mesh/mesh.cc
    draco/mesh/mesh_attribute_corner_table.cc
    draco/mesh/mesh_cleanup.cc
    draco/mesh/mesh_features.cc
    draco/mesh/mesh_misc_functions.cc
    draco/mesh/mesh_splitter.cc
    draco/mesh/mesh_stripifier.cc
    draco/mesh/mesh_utils.cc
    draco/mesh/triangle_soup_mesh_builder.cc
    draco/metadata/geometry_metadata.cc
    draco/metadata/metadata.cc
    draco/metadata/metadata_decoder.cc
    draco/metadata/metadata_encoder.cc
    draco/metadata/property_attribute.cc
    draco/metadata/property_table.cc
    draco/metadata/structural_metadata.cc
    draco/metadata/structural_metadata_schema.cc
    draco/point_cloud/point_cloud.cc
    draco/point_cloud/point_cloud_builder.cc
)
add_library(draco::draco ALIAS draco)

# The parent of draco/, so the includes read <draco/compression/decode.h> as with an installed Draco.
target_include_directories(draco SYSTEM
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_features(draco PUBLIC cxx_std_17)
set_target_properties(draco PROPERTIES POSITION_INDEPENDENT_CODE ON)

if (MSVC)
    # As Draco's own build (cmake/draco_build_definitions.cmake).
    target_compile_definitions(draco PRIVATE _CRT_SECURE_NO_DEPRECATE=1 NOMINMAX=1)
    target_compile_options(draco PRIVATE /W0)
else ()
    target_compile_options(draco PRIVATE -w)
endif ()
