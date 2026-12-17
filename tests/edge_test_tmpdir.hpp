#ifndef EDGE_TEST_TMPDIR_HPP
#define EDGE_TEST_TMPDIR_HPP

// One Catch2 listener for every test executable that touches Slic3r::temporary_dir().
//
// Many test cases call Slic3r::set_temporary_dir() into a scratch folder of their own and never put
// it back. Run in one process with other files' cases (edgebuild runs each test exe in shards, and a
// plain run is one process), a later case then wrote its 3MF backup into a folder that was already
// deleted and failed. The listener gives the run one folder under the process's own temp folder
// (TMP/TEMP, so concurrent shards never share it), sets temporary_dir() to it before the run, and
// sets it back, recreating the folder if a case removed it, before EVERY test case. Per-case
// restores in the tests stay (they are harmless).
//
// Include catch_main.hpp first, then use, at namespace scope in the exe's main file:
//     EDGE_TEST_TEMPORARY_DIR_LISTENER("edgeslicer_foo_tests_")
// optionally with a second statement-block argument run once at the start of the run, e.g. the
// UTF-8 boost::filesystem setup.

#include <edge_test_scratch.hpp>

#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <string>

namespace edge_test {

class TemporaryDirListener : public Catch::TestEventListenerBase
{
public:
    TemporaryDirListener(Catch::ReporterConfig const &config, const char *prefix)
        : Catch::TestEventListenerBase(config), m_prefix(prefix) {}

    void testRunStarting(Catch::TestRunInfo const &info) override
    {
        Catch::TestEventListenerBase::testRunStarting(info);
        m_dir = boost::filesystem::temp_directory_path() / (m_prefix + std::to_string(Slic3r::get_current_pid()));
        boost::filesystem::create_directories(m_dir);
        edge_test::set_run_dir(m_dir);
        reset();
    }

    void testCaseStarting(Catch::TestCaseInfo const &info) override
    {
        reset();
        Catch::TestEventListenerBase::testCaseStarting(info);
    }

    void testRunEnded(Catch::TestRunStats const &stats) override
    {
        try {
            reset();
            boost::system::error_code ec;
            boost::filesystem::remove_all(m_dir, ec);
        } catch (...) {
            // Cleanup must never throw out of a Catch2 listener.
        }
        Catch::TestEventListenerBase::testRunEnded(stats);
    }

private:
    void reset()
    {
        try {
            if (m_dir.empty())
                return;
            boost::system::error_code ec;
            boost::filesystem::create_directories(m_dir, ec);
            if (Slic3r::temporary_dir() != m_dir.string())
                Slic3r::set_temporary_dir(m_dir.string());
        } catch (...) {
        }
    }

    std::string             m_prefix;
    boost::filesystem::path m_dir;
};

} // namespace edge_test

#define EDGE_TEST_TEMPORARY_DIR_LISTENER(PREFIX)                                                          \
    namespace {                                                                                           \
    struct EdgeTemporaryDirListener : edge_test::TemporaryDirListener                                     \
    {                                                                                                     \
        explicit EdgeTemporaryDirListener(Catch::ReporterConfig const &config)                            \
            : edge_test::TemporaryDirListener(config, PREFIX) {}                                          \
    };                                                                                                    \
    }                                                                                                     \
    CATCH_REGISTER_LISTENER(EdgeTemporaryDirListener)

#endif // EDGE_TEST_TMPDIR_HPP
