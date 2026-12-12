#include <catch_main.hpp>

#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <string>

namespace {

// The application sets temporary_dir() at startup; without it the 3MF reader puts its backup
// folder under "/snapmaker_orca_model", which the read-only root on macOS refuses (on Windows it
// lands in C:\). Give the whole run its own folder under the system temp dir. A listener, not a
// static initializer: temporary_dir() is a namespace-scope std::string in another translation unit.
struct TemporaryDirListener : Catch::TestEventListenerBase
{
    using TestEventListenerBase::TestEventListenerBase;

    void testRunStarting(Catch::TestRunInfo const &info) override
    {
        TestEventListenerBase::testRunStarting(info);
        m_dir = boost::filesystem::temp_directory_path() /
            ("edgeslicer_slic3rutils_tests_" + std::to_string(Slic3r::get_current_pid()));
        boost::filesystem::create_directories(m_dir);
        Slic3r::set_temporary_dir(m_dir.string());
    }

    void testRunEnded(Catch::TestRunStats const &stats) override
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(m_dir, ec);
        TestEventListenerBase::testRunEnded(stats);
    }

    boost::filesystem::path m_dir;
};

} // namespace

CATCH_REGISTER_LISTENER(TemporaryDirListener)

#ifdef EDGE_PYTHON_PLUGINS
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

namespace {

// The plugin tests exercise the early slicing-step hooks, which ship off by default (H7, a user
// preference read when the hooks are installed). Turn them on for the run; the H7 test turns
// them off again around its own check. The same listener keeps fixture imports in-process (D3):
// the existing cases call into capabilities directly. The D3 tests switch to helper import.
struct PluginInProcessStepsOn : Catch::TestEventListenerBase
{
    using TestEventListenerBase::TestEventListenerBase;

    void testRunStarting(Catch::TestRunInfo const &info) override
    {
        TestEventListenerBase::testRunStarting(info);
        Slic3r::plugin_prefs::set_override_for_testing(Slic3r::plugin_prefs::k_in_process_steps, 1);
        Slic3r::plugin_import::set_in_process_import_for_testing(true);
    }
};

// Finalizes the embedded interpreter once, after the last test case, and never between cases.
// CPython cannot be reinitialized after Py_Finalize.
struct PythonInterpreterRunEnd : Catch::TestEventListenerBase
{
    using TestEventListenerBase::TestEventListenerBase;

    void testRunEnded(Catch::TestRunStats const &stats) override
    {
        if (Slic3r::PythonInterpreter::instance().is_initialized()) {
            Slic3r::PluginManager::instance().shutdown();
            Slic3r::PythonInterpreter::instance().shutdown();
        }
        TestEventListenerBase::testRunEnded(stats);
    }
};

} // namespace

CATCH_REGISTER_LISTENER(PythonInterpreterRunEnd)
CATCH_REGISTER_LISTENER(PluginInProcessStepsOn)
#endif
