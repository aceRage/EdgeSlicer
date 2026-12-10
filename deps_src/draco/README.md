# Draco (vendored)

Google Draco 1.5.7, Apache-2.0 (see LICENSE and AUTHORS). Source:
https://github.com/google/draco/archive/refs/tags/1.5.7.zip
(SHA256 27b72ba2d5ff3d0a9814ad40d4cb88f8dc89a35491c0866d952473f8f9416b77, the release OrcaSlicer pins in deps/Draco/Draco.cmake).

Used by `src/libslic3r/Format/DRC.cpp` to read and write `.drc` files.

## What was taken

From the release's `src/draco/`, unchanged: `attributes/`, `compression/`, `core/`, `mesh/`, `metadata/`
and `point_cloud/`, without the tests (`*_test.cc`, `draco_test_*`, `draco_tests.cc`).

Left out:
- `io/`, `animation/`, `scene/`, `texture/`, `material/`, `tools/`, `javascript/`, `maya/`, `unity/`: not needed to
  decode or encode a mesh from memory.
- `mesh/mesh_are_equivalent.{h,cc}`: a comparison helper that needs `texture/`.

Added by EdgeSlicer: `CMakeLists.txt`, this file, and `draco/draco_features.h` (Draco's CMake build generates
that header; ours lists the features of a default build, without `DRACO_TRANSCODER_SUPPORTED`).

## Updating

Download the new release, check its hash, replace the six directories with the same filter, and refresh the
source list in `CMakeLists.txt`. Compare the feature list in `draco_features.h` with the release's
`cmake/draco_options.cmake`.
