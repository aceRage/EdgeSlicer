# TODO Add individual tests as executables in separate directories
# add_subirectory(<testcase>)

set(TEST_DATA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/data)
file(TO_NATIVE_PATH "${TEST_DATA_DIR}" TEST_DATA_DIR)

add_library(Catch2 INTERFACE)
list (APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake/modules/Catch2)
target_include_directories(Catch2 INTERFACE ${CMAKE_CURRENT_LIST_DIR})
add_library(Catch2::Catch2 ALIAS Catch2)
target_compile_definitions(Catch2 INTERFACE -DCATCH_CONFIG_ENABLE_BENCHMARKING)
if (APPLE)
	# OSX builds targeting OSX 10.9 do not support new std::uncought_exception()
	# see https://github.com/catchorg/Catch2/issues/1218
	target_compile_definitions(Catch2 INTERFACE -DCATCH_CONFIG_NO_CPP17_UNCAUGHT_EXCEPTIONS)
endif()
include(Catch)

set(CATCH_EXTRA_ARGS "" CACHE STRING "Extra arguments for catch2 test suites.")

# The source-tree paths the tests read fixtures from live in ONE generated translation unit
# (test_data_paths) instead of -D values on every test source. With the paths on every compile line,
# the ~500 test objects differed per worktree and a compiler cache (sccache on the build VM) could
# never share them. edge_test_paths.hpp is force-included into every test source, so TEST_DATA_DIR,
# SLIC3R_TEST_RESOURCES_DIR, SLICE_V1_FIXTURES_DIR and PAINT_V1_FIXTURES_DIR keep working as before,
# except that they are now const char * expressions rather than string literals (no TEST_DATA_DIR "/x").
set(EDGE_TEST_DATA_DIR "${TEST_DATA_DIR}")
set(EDGE_TEST_RESOURCES_DIR "${PROJECT_SOURCE_DIR}/resources")
set(EDGE_TEST_SLICE_V1_DIR "${CMAKE_CURRENT_SOURCE_DIR}/slic3rutils/slice_v1")
set(EDGE_TEST_PAINT_V1_DIR "${CMAKE_CURRENT_SOURCE_DIR}/slic3rutils/paint_v1")
set(EDGE_TEST_SKIP_OBJECTS_V1_DIR "${CMAKE_CURRENT_SOURCE_DIR}/slic3rutils/skip_objects_v1")
configure_file(edge_test_paths.cpp.in "${CMAKE_CURRENT_BINARY_DIR}/edge_test_paths.cpp" @ONLY)
add_library(test_data_paths STATIC "${CMAKE_CURRENT_BINARY_DIR}/edge_test_paths.cpp" edge_test_paths.hpp)
target_include_directories(test_data_paths PUBLIC ${CMAKE_CURRENT_LIST_DIR})
set_property(TARGET test_data_paths PROPERTY FOLDER "tests")

add_library(test_common INTERFACE)
target_compile_definitions(test_common INTERFACE CATCH_CONFIG_FAST_COMPILE)
target_link_libraries(test_common INTERFACE Catch2::Catch2 test_data_paths)
# Force-included by name; found through the tests/ include directory (test_data_paths, Catch2).
if (MSVC)
    target_compile_options(test_common INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/FIedge_test_paths.hpp>)
else ()
    target_compile_options(test_common INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include edge_test_paths.hpp>")
endif ()

if (APPLE)
    target_link_libraries(test_common INTERFACE "-liconv -framework IOKit" "-framework CoreFoundation" -lc++)
endif()

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

add_subdirectory(libnest2d)
add_subdirectory(libslic3r)
# The automation core (OrcaSlicer #17819) is built only with the GUI: src/CMakeLists.txt adds it there.
if (TARGET libslic3r_automation)
    add_subdirectory(automation)
endif ()
add_subdirectory(slic3rutils)
add_subdirectory(fff_print)
add_subdirectory(slice_compare_cli)
add_subdirectory(cpp17 EXCLUDE_FROM_ALL)    # does not have to be built all the time
add_subdirectory(fuzz_gltf EXCLUDE_FROM_ALL) # glTF reader fuzz driver, built on demand

# Profile sanity check: every bed model/texture, cover image and "inherits" parent a
# vendor profile names has to resolve to a file that exists. These all fail silently at
# runtime (the load sites gate on exists() or swallow the exception), so without this the
# only symptom is a degraded bed or an empty printer-picker card. GitHub Actions runs the
# same script via check_profiles.yml; this makes `ctest -R profile` catch it locally too.
# Needs no compilation, so it is registered here rather than in a C++ test target.
find_package(Python3 COMPONENTS Interpreter QUIET)
if (Python3_Interpreter_FOUND)
    add_test(NAME profile_assets
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/scripts/orca_extra_profile_check.py
                     --check-assets)
    set_tests_properties(profile_assets PROPERTIES LABELS "profile")

    # Every filament a machine names in default_materials / default_filament_profile has to
    # resolve to a preset that exists, in the vendor's own library or in OrcaFilamentLibrary.
    # A name that does not silently disappears from the material picker at runtime. Kept as a
    # test of its own so the two failure modes stay distinguishable; --no-check-assets because
    # --check-assets defaults to on and profile_assets already covers it.
    add_test(NAME profile_materials
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/scripts/orca_extra_profile_check.py
                     --check-materials --no-check-assets)
    set_tests_properties(profile_materials PROPERTIES LABELS "profile")

    # No two vendors may ship the same user-selectable preset display name, and no two
    # presets may claim the same "renamed_from" old name. Both are errors for upstream's
    # profile validator (the binary check_profiles.yml downloads), and both are invisible
    # here at runtime: merge_presets special-cases the Snapmaker bundle so a clashing
    # Snapmaker preset survives next to BBL's, but which one find_preset then returns
    # depends on load order, i.e. on the filesystem. This is the regression guard for the
    # Snapmaker generics rename (Generic X -> Generic X @U1 0.4 nozzle).
    add_test(NAME profile_names
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/scripts/check_preset_name_clashes.py
                     -p ${PROJECT_SOURCE_DIR}/resources/profiles)
    set_tests_properties(profile_names PROPERTIES LABELS "profile")

    # Every source file with a text in L(), _L(), _u8L() ... has to be in localization/i18n/list.txt (or, with a
    # reason, in list_excluded.txt): the texts of a file that is in neither stay English in every language, and nothing
    # else says so. GitHub Actions runs the same script (check_translation_sources.yml).
    add_test(NAME i18n_source_list
             COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/scripts/i18n_catalog.py check)
    set_tests_properties(i18n_source_list PROPERTIES LABELS "i18n")
else()
    message(STATUS "Python3 interpreter not found - skipping the profile and translation tests")
endif()
