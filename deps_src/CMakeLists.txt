cmake_minimum_required(VERSION 3.13)
project(deps_src)

# Include all dependency subdirectories

# Header-only libraries (INTERFACE)
add_subdirectory(agg)
add_subdirectory(ankerl)
add_subdirectory(cgltf)       # glTF 2.0 / GLB parser (single header, MIT)
add_subdirectory(fast_float)
add_subdirectory(nanosvg)
add_subdirectory(nlohmann)
add_subdirectory(stb_dxt)     # Header-only STB DXT compression library

# Static libraries
add_subdirectory(Shiny)
add_subdirectory(admesh)
add_subdirectory(clipper)
# Clipper2 3.0.0 (PolyClipping); built alongside Clipper1. Production ClipperUtils
# still uses Clipper1 until the Clipper2 migration PR. See deps_src/clipper2/NOTICE.md.
add_subdirectory(clipper2)
add_subdirectory(draco)        # Draco mesh compression, .drc files (Apache-2.0, see draco/README.md)
add_subdirectory(colorsolver)  # nearest reachable filament mix (AGPL-3.0, see colorsolver/NOTICE)

add_subdirectory(glu-libtess)
add_subdirectory(hidapi)
add_subdirectory(hints)        # Hints library with utility executable
add_subdirectory(imgui)
add_subdirectory(imguizmo)
add_subdirectory(libigl)
add_subdirectory(libnest2d)
add_subdirectory(mcut)
add_subdirectory(mdns)        # mDNS / DNS-SD (mjansson/mdns public domain + cxmdns AGPL-3.0, see mdns/NOTICE.md)
add_subdirectory(meshoptimizer)   # EXT_meshopt_compression decoder (MIT, decoder only)
add_subdirectory(miniz)
add_subdirectory(minilzo)
add_subdirectory(qhull)
add_subdirectory(qoi)
add_subdirectory(semver)      # Semver static library

# Eigen header-only library
add_subdirectory(eigen)
