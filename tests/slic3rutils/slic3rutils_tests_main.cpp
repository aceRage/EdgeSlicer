#include <catch_main.hpp>

#include <edge_test_tmpdir.hpp>

#include <boost/filesystem.hpp>

#include <string>

// The application sets temporary_dir() at startup; without it the 3MF reader puts its backup
// folder under "/snapmaker_orca_model", which the read-only root on macOS refuses (on Windows it
// lands in C:\). Give the whole run its own folder under the system temp dir, and reset
// temporary_dir() to it before every case (edge_test_tmpdir.hpp).
EDGE_TEST_TEMPORARY_DIR_LISTENER("edgeslicer_slic3rutils_tests_")

#ifdef EDGE_PYTHON_PLUGINS
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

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

    // AppContainer profiles belong to the Windows user and outlive the test's folders. A profile is one plugin
    // in one data folder, so every run makes new ones: take away those it made. After every case, because a run
    // that is killed does not get to its end.
    void testCaseEnded(Catch::TestCaseStats const &stats) override
    {
        Slic3r::plugin_ipc::delete_all_test_created_parent_sandbox_profiles(/*keep_last=*/true);
        TestEventListenerBase::testCaseEnded(stats);
    }

    void testRunEnded(Catch::TestRunStats const &stats) override
    {
        if (Slic3r::PythonInterpreter::instance().is_initialized()) {
            Slic3r::PluginManager::instance().shutdown();
            Slic3r::PythonInterpreter::instance().shutdown();
        }
        Slic3r::plugin_ipc::delete_all_test_created_parent_sandbox_profiles();
        TestEventListenerBase::testRunEnded(stats);
    }
};

} // namespace

CATCH_REGISTER_LISTENER(PythonInterpreterRunEnd)
CATCH_REGISTER_LISTENER(PluginInProcessStepsOn)
#endif
