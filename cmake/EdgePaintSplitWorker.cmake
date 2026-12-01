# Paint Split Rust worker, P1 (tests/design_paint_split_rust_worker.md 3.1): builds tools/paint_split_worker with cargo
# and installs edgeslicer-paint-split.exe next to EdgeSlicer.exe. Windows only for now (D5); Mac and Linux follow in P4.
#
# EDGESLICER_PAINT_SPLIT_WORKER defaults to ON when cargo is found (rustup's %USERPROFILE%\.cargo\bin is searched as
# well as PATH) and OFF otherwise; OFF builds exactly as before and Paint Split uses its built-in engine. The worker is
# only used when Preferences > Develop mode > "Paint Split: external engine" is on.
#
# Manifold: the worker links Manifold 3.5.2, the version deps/Manifold pins, built here from the same source tarball with
# the C bindings on (MANIFOLD_CBIND needs CROSS_SECTION; the boolean2 backend avoids Clipper2). The tarball is the deps'
# own download cache (deps/DL_CACHE/Manifold, found next to the deps prefix or in this tree); EDGE_MANIFOLD_TARBALL
# overrides it. Without one, the deps' pinned URL and hash are used, as the deps build does.
#
# Cost: once per build tree about 20 s (Manifold) + 15 s (cargo, the dist profile); afterwards cargo's no-op check, about
# a second, on every build that includes the app or libslic3r_tests.
#
# Sets PAINT_SPLIT_WORKER_EXE (the built exe) when on.

if (NOT WIN32)
    return()
endif ()

find_program(EDGE_CARGO cargo HINTS "$ENV{CARGO_HOME}/bin" "$ENV{USERPROFILE}/.cargo/bin")
if (EDGE_CARGO)
    set(_psw_default ON)
else ()
    set(_psw_default OFF)
endif ()
option(EDGESLICER_PAINT_SPLIT_WORKER "Build the Paint Split Rust worker (edgeslicer-paint-split.exe; needs cargo)" ${_psw_default})
if (NOT EDGESLICER_PAINT_SPLIT_WORKER)
    message(STATUS "Paint Split worker: off (cargo: ${EDGE_CARGO})")
    return()
endif ()
if (NOT EDGE_CARGO)
    message(FATAL_ERROR "EDGESLICER_PAINT_SPLIT_WORKER is ON but cargo was not found")
endif ()

set(EDGE_MANIFOLD_TARBALL "" CACHE FILEPATH "manifold-3.5.2.tar.gz for the Paint Split worker (empty: the deps' download cache)")
set(_psw_mf_sha ce5f4d87877daca99a910d0af73c028f2a36b9288dd2bf3cd1cecf8faff9f7c8)
set(_psw_mf_url "${EDGE_MANIFOLD_TARBALL}")
if (NOT _psw_mf_url)
    set(_psw_candidates "${CMAKE_SOURCE_DIR}/deps/DL_CACHE/Manifold/manifold-3.5.2.tar.gz")
    foreach (_p ${CMAKE_PREFIX_PATH})
        # <deps>/build/OrcaSlicer_dep/usr/local -> <deps>/DL_CACHE
        list(APPEND _psw_candidates "${_p}/../../../../DL_CACHE/Manifold/manifold-3.5.2.tar.gz")
    endforeach ()
    foreach (_c ${_psw_candidates})
        get_filename_component(_c "${_c}" ABSOLUTE)
        if (EXISTS "${_c}")
            set(_psw_mf_url "${_c}")
            break()
        endif ()
    endforeach ()
endif ()
if (NOT _psw_mf_url)
    set(_psw_mf_url "https://github.com/elalish/manifold/releases/download/v3.5.2/manifold-3.5.2.tar.gz")
endif ()

set(_psw_root "${CMAKE_BINARY_DIR}/paint_split_worker")
set(_psw_mf_prefix "${_psw_root}/manifold")
include(ExternalProject)
ExternalProject_Add(psw_manifold
    URL "${_psw_mf_url}"
    URL_HASH SHA256=${_psw_mf_sha}
    PREFIX "${_psw_root}/manifold_build"
    INSTALL_DIR "${_psw_mf_prefix}"
    CMAKE_ARGS
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
        -DCMAKE_POLICY_DEFAULT_CMP0091=NEW
        -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL
        -DMANIFOLD_TEST=OFF
        -DMANIFOLD_PAR=OFF
        -DMANIFOLD_CROSS_SECTION=ON
        -DMANIFOLD_CROSS_SECTION_BACKEND=boolean2
        -DMANIFOLD_CBIND=ON
        -DMANIFOLD_DOWNLOADS=OFF
        -DMANIFOLD_EXPORT=OFF
        -DMANIFOLD_DEBUG=OFF
        -DMANIFOLD_PYBIND=OFF
        -DMANIFOLD_JSBIND=OFF
        -DBUILD_SHARED_LIBS=OFF
    BUILD_BYPRODUCTS "${_psw_mf_prefix}/lib/manifold.lib" "${_psw_mf_prefix}/lib/manifoldc.lib"
    DOWNLOAD_EXTRACT_TIMESTAMP ON
)

set(EDGESLICER_CARGO_JOBS 12 CACHE STRING "cargo -j for the Paint Split worker")
set(_psw_src "${CMAKE_SOURCE_DIR}/tools/paint_split_worker")
set(_psw_target "${_psw_root}/target")
set(PAINT_SPLIT_WORKER_EXE "${_psw_target}/dist/edgeslicer-paint-split.exe")
# cargo decides what is out of date itself; with nothing to do it takes about a second.
add_custom_target(paint_split_worker ALL
    COMMAND ${CMAKE_COMMAND} -E env "CARGO_TARGET_DIR=${_psw_target}" "PSW_MANIFOLD_PREFIX=${_psw_mf_prefix}"
            "${EDGE_CARGO}" build --profile dist --locked --bin edgeslicer-paint-split -j ${EDGESLICER_CARGO_JOBS}
    WORKING_DIRECTORY "${_psw_src}"
    BYPRODUCTS "${PAINT_SPLIT_WORKER_EXE}"
    COMMENT "cargo build: edgeslicer-paint-split"
    VERBATIM
)
add_dependencies(paint_split_worker psw_manifold)
install(PROGRAMS "${PAINT_SPLIT_WORKER_EXE}" DESTINATION ".")
message(STATUS "Paint Split worker: on (cargo ${EDGE_CARGO}, Manifold from ${_psw_mf_url})")
