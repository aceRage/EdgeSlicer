// The automation suite's main file.
// Edge: Catch2 v2 has no Catch2WithMain target; catch_main.hpp defines main() and the per-case watchdog.
#include <catch_main.hpp>

#include <edge_test_tmpdir.hpp>

// Cases here point temporary_dir() at scratch folders; every case starts from the run's own one.
EDGE_TEST_TEMPORARY_DIR_LISTENER("edgeslicer_automation_tests_")
