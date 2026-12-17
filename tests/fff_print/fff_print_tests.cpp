#include <catch_main.hpp>

#include <edge_test_tmpdir.hpp>

#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"

#include <boost/filesystem.hpp>

#include <string>

// The application sets temporary_dir() at startup; without it the 3MF reader puts its backup
// folder under "/snapmaker_orca_model", which the read-only root on macOS refuses (on Windows it
// lands in %TEMP%\snapmaker_orca_model). Give the whole run its own folder under the system temp
// dir, and reset temporary_dir() to it before every case (edge_test_tmpdir.hpp).
EDGE_TEST_TEMPORARY_DIR_LISTENER("edgeslicer_fff_print_tests_")
