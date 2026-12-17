# Clipper2 (vendored)

- Upstream: [PolyClipping/Clipper2](https://github.com/PolyClipping/Clipper2) **3.0.0**
- Taken from OrcaSlicer `main` (`deps_src/clipper2`) after Orca #18293 (3.0.0) and #18349 (`HasStrayPaths`)
- License: Boost Software License 1.0 (see headers)

## Local patches (keep on upgrade)

Marked with `Orca:` in the sources:

| Change | File |
| --- | --- |
| Concave joins at edge crossing | `Clipper2Lib/src/clipper.offset.cpp` |
| Rounded arc steps | `Clipper2Lib/src/clipper.offset.cpp` |
| `ClipperOffset::HasStrayPaths()` | `Clipper2Lib/include/clipper2/clipper.offset.h` |
| MSVC: `static constexpr` for IsTwistARegion locals (upstream PolyClipping) | `Clipper2Lib/src/clipper.engine.cpp` |
| MSVC: `NOMINMAX` on Clipper2 target | `CMakeLists.txt` |

`clipper2_z.cpp` / `clipper2_z.hpp` compile a Z-enabled second copy under `Clipper2Lib_Z`.

## Edge stack note

PR1 vendored this library. PR2 migrates production `ClipperUtils` / `ClipperZUtils` onto Clipper2.
Clipper1 remains linked for a few dual-stack call sites (SVG Path draw, ShortestPath PolyNodes, Arrange/libnest2d) until a later retire-C1 PR.
