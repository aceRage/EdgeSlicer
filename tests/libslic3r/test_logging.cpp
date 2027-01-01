#include <catch2/catch.hpp>

#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/core/core.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>
#include <fstream>
#include <string>

#include "libslic3r/Utils.hpp"

using namespace Slic3r;

namespace {
struct ScopedTemporaryDir
{
    explicit ScopedTemporaryDir(const std::string &tag)
    {
        m_path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path(tag + "-%%%%%%%%");
        boost::filesystem::create_directories(m_path);
    }
    ~ScopedTemporaryDir()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(m_path, ec);
    }
    const boost::filesystem::path &path() const { return m_path; }
    ScopedTemporaryDir(const ScopedTemporaryDir &)            = delete;
    ScopedTemporaryDir &operator=(const ScopedTemporaryDir &) = delete;

private:
    boost::filesystem::path m_path;
};

// Restores the log level on scope exit. Edge has no command-line log-level override.
struct ScopedLoggingLevel
{
    const unsigned int level = get_logging_level();
    ~ScopedLoggingLevel() { set_logging_level(level); }
};

// Points data_dir() at dir and undoes what set_log_path_and_level() changes. The file sink is removed
// because it recreates its folder on every record, and later tests would write logs into the removed temp dir.
struct ScopedLogSetup
{
    explicit ScopedLogSetup(const boost::filesystem::path &dir) : previous_data_dir(data_dir())
    {
        // Edge's set_data_dir() still throws when it cannot create the directory. It assigns
        // data_dir() first, so logging still sees this path.
        try {
            set_data_dir(dir.string());
        } catch (const std::exception &) {
        }
    }
    ~ScopedLogSetup()
    {
        boost::log::core::get()->remove_all_sinks();
        try {
            set_data_dir(previous_data_dir);
        } catch (const std::exception &) {
        }
    }
    ScopedLoggingLevel level;
    std::string        previous_data_dir;
};

void write_file(const boost::filesystem::path &path) { std::ofstream(path.string()) << 'x'; }
} // namespace

TEST_CASE("Logging does not throw when the log directory cannot be created", "[Logging]")
{
    ScopedTemporaryDir temp("edge-logging");
    const boost::filesystem::path blocker = temp.path() / "blocker";
    write_file(blocker);
    // A path below a regular file can never be created, on Windows or on POSIX.
    ScopedLogSetup setup(blocker / "data");

    CHECK_NOTHROW(set_log_path_and_level("logging-test", 3));
    CHECK_NOTHROW([] { BOOST_LOG_TRIVIAL(info) << "log record with an unwritable data directory"; }());
}

TEST_CASE("Logging does not throw when the log file cannot be opened", "[Logging]")
{
    ScopedTemporaryDir temp("edge-logging");
    // A regular file where the log folder belongs passes the folder check, so only opening the file fails.
    write_file(temp.path() / "log");
    ScopedLogSetup setup(temp.path());

    CHECK_NOTHROW(set_log_path_and_level("logging-test", 3));
    CHECK_NOTHROW([] { BOOST_LOG_TRIVIAL(info) << "log record that cannot be written"; }());
}
