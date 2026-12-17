# Ultra: Manifold - robust, guaranteed-manifold mesh booleans (Apache-2.0).
# Used as the primary backend of the Mesh Boolean gizmo, with MCUT as fallback.
Snapmaker_Orca_add_cmake_project(Manifold
  URL "https://github.com/elalish/manifold/releases/download/v3.5.2/manifold-3.5.2.tar.gz"
  URL_HASH SHA256=ce5f4d87877daca99a910d0af73c028f2a36b9288dd2bf3cd1cecf8faff9f7c8
  # MANIFOLD_PAR: the TBB backend, on the deps' own static TBB (find_package(TBB) under CMAKE_PREFIX_PATH), so
  # Manifold shares the slicer's one TBB scheduler. Measured on the Paint Split Rust spike (P0, section 4).
  DEPENDS dep_TBB
  CMAKE_ARGS
    -DMANIFOLD_TEST:BOOL=OFF
    -DMANIFOLD_PAR:BOOL=ON
    -DMANIFOLD_USE_BUILTIN_TBB:BOOL=OFF
    -DMANIFOLD_CROSS_SECTION:BOOL=OFF
    -DMANIFOLD_EXPORT:BOOL=OFF
    -DMANIFOLD_DEBUG:BOOL=OFF
    -DBUILD_SHARED_LIBS:BOOL=OFF
)

if (MSVC)
    add_debug_dep(dep_Manifold)
endif ()
