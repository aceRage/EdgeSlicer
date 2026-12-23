// The nanosvg implementation, alone in its own translation unit (as in tests/fuzz_gltf).
//
// libnest2d links libslic3r, which references nsvgParse / nsvgParseFromFile / nsvgDelete; their
// definitions live in the GUI module, which a test binary does not link, so the executable provides
// them. Without this file libnest2d_tests does not link (LNK2001 on nsvgParseFromFile, 2026-12-11).
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"
