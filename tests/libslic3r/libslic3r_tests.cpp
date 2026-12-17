#include <catch_main.hpp>

#include <edge_test_tmpdir.hpp>

#include "libslic3r/Utils.hpp"
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"

#include <boost/filesystem.hpp>
#include <boost/nowide/filesystem.hpp>

#include <string>

namespace {

// UTF-8 boost::filesystem paths for the whole run, as the application sets them at startup
// (Snapmaker_Orca.cpp). It must happen here, before any test runs, and never in a test:
// path::imbue() swaps a process-wide locale and frees the old codecvt facet, while the 3MF
// backup worker thread (_BBS_Backup_Manager, bbs_3mf.cpp) may be converting a path with it.
// Every Model that load_bbs_3mf gave a backup folder queues a RemoveBackup task for that
// thread when it is destroyed, so a test that imbued right after earlier 3MF round trips
// crashed with SIGSEGV now and then (edgebuild jobs 2105, 2119). Registered before the
// temporary-dir listener so the temp path is already UTF-8 aware when that one creates it.
struct NowideFilesystemListener : Catch::TestEventListenerBase
{
    using TestEventListenerBase::TestEventListenerBase;

    void testRunStarting(Catch::TestRunInfo const &info) override
    {
        TestEventListenerBase::testRunStarting(info);
        boost::nowide::nowide_filesystem();
    }
};

} // namespace

CATCH_REGISTER_LISTENER(NowideFilesystemListener)

// Same isolation as fff_print_tests: load_bbs_3mf / Model backups otherwise land in
// %TEMP%\snapmaker_orca_model (or /snapmaker_orca_model on a read-only macOS root). Also resets
// temporary_dir() before every case (edge_test_tmpdir.hpp).
EDGE_TEST_TEMPORARY_DIR_LISTENER("edgeslicer_libslic3r_tests_")

namespace {

TEST_CASE("sort_remove_duplicates", "[utils]") {
	std::vector<int> data_src = { 3, 0, 2, 1, 15, 3, 5, 6, 3, 1, 0 };
	std::vector<int> data_dst = { 0, 1, 2, 3, 5, 6, 15 };
	Slic3r::sort_remove_duplicates(data_src);
    REQUIRE(data_src == data_dst);
}

TEST_CASE("string_printf", "[utils]") {
    SECTION("Empty format with empty data should return empty string") {
        std::string outs = Slic3r::string_printf("");
        REQUIRE(outs.empty());
    }
    
    SECTION("String output length should be the same as input") {
        std::string outs = Slic3r::string_printf("1234");
        REQUIRE(outs.size() == 4);
    }
    
    SECTION("String format should be interpreted as with sprintf") {
        std::string outs = Slic3r::string_printf("%d %f %s", 10, 11.4, " This is a string");
        char buffer[1024];
        
        sprintf(buffer, "%d %f %s", 10, 11.4, " This is a string");
        
        REQUIRE(outs.compare(buffer) == 0);
    }
    
    SECTION("String format should survive large input data") {
        std::string input(2048, 'A');
        std::string outs = Slic3r::string_printf("%s", input.c_str());
        REQUIRE(outs.compare(input) == 0);
    }
}

}

// Regression pair for edge_test_tmpdir.hpp: the first case leaks temporary_dir() into a folder it
// then removes, the way many cases did; the second (declared after it, so it runs after it in the
// same file) must still see the run's own, existing folder.
TEST_CASE("temporary_dir: a case that leaks it into a removed folder", "[tmpdir_reset]")
{
    const boost::filesystem::path gone = boost::filesystem::temp_directory_path() /
        ("edgeslicer_tmpdir_leak_" + std::to_string(Slic3r::get_current_pid()));
    boost::filesystem::create_directories(gone);
    Slic3r::set_temporary_dir(gone.string());
    boost::filesystem::remove_all(gone);
    CHECK_FALSE(boost::filesystem::exists(Slic3r::temporary_dir()));
    // Deliberately not restored.
}

TEST_CASE("temporary_dir: the next case starts from the run's own existing folder", "[tmpdir_reset]")
{
    const boost::filesystem::path dir = Slic3r::temporary_dir();
    CHECK_FALSE(dir.empty());
    CHECK(boost::filesystem::is_directory(dir));
    CHECK(dir.filename().string().rfind("edgeslicer_libslic3r_tests_", 0) == 0);
}
