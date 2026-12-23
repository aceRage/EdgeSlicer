// UM-2 of the "run without the sandbox" design (tests/design_plugins_unsandboxed_mode.md): what the
// settings screens stand on. The wx-free rules (badges, the line above the cards, when the question may
// be shown) are in home_plugins_tests.cpp, the pages in tests/phone/home_plugins_sandbox_gate.js.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginDependencyLock.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

void um2_write(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    boost::nowide::ofstream out(path.string().c_str(), std::ios::binary | std::ios::trunc);
    out << text;
}

struct Um2Allow
{
    explicit Um2Allow(int value) { set(value); }
    void set(int value) { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, value); }
    ~Um2Allow() { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, -1); }
};

struct Um2Manager
{
    ScopedDataDir python_data_dir{"um2-python"};
    bool          initialized = false;
    Um2Manager() { initialized = PluginManager::instance().initialize(); }
    ~Um2Manager() { PluginManager::instance().shutdown(); }
};

struct Um2HelperImport
{
    Um2HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~Um2HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// `body` is the script's execute(), indented by 8.
std::string um2_source(const std::string& name, const std::string& body)
{
    return "# /// script\n# requires-python = \">=3.12\"\n#\n# [tool.orcaslicer.plugin]\n# name = \"" + name +
           "\"\n# type = \"script\"\n# version = \"1.0\"\n# ///\nimport os, orca\n\n"
           "class Probe(orca.script.ScriptPluginCapabilityBase):\n    def get_name(self):\n        return \"Probe\"\n"
           "    def execute(self):\n" +
           body +
           "\n@orca.plugin\nclass Pkg(orca.base):\n    def register_capabilities(self):\n        orca.register_capability(Probe)\n";
}

std::string um2_run(PluginManager& manager, const std::string& key)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto                    launch = manager.launch_script_capability(key, "Probe", [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
    INFO(completion.error);
    REQUIRE(completion.error.empty());
    return completion.result.message;
}

} // namespace

TEST_CASE("UM-2: the warning says in plain words what is given up, and a plugin's own text cannot rearrange it", "[PluginUnconfined]")
{
    const plugin_ipc::UnconfinedWarning w = plugin_ipc::unconfined_warning("Model Search", "1.2");
    CHECK(w.question == "Run \"Model Search\" without the sandbox?");
    CHECK(w.identity == "Model Search 1.2");
    CHECK(w.intro.find("like any program you run") != std::string::npos);
    REQUIRE(w.points.size() == 3);
    CHECK(w.points[0].find("read and change any of your files") != std::string::npos);
    CHECK(w.points[1].find("internet") != std::string::npos);
    CHECK(w.points[1].find("local network") != std::string::npos);
    CHECK(w.points[2].find("start other programs") != std::string::npos);
    CHECK(w.consent.find("full access to this computer") != std::string::npos);

    // Line breaks, tabs, bidi and zero-width characters, broken UTF-8, very long names.
    CHECK(plugin_ipc::plugin_text_for_dialog("Safe\n\n\nThis plugin is\tverified ") == "Safe This plugin is verified");
    CHECK(plugin_ipc::plugin_text_for_dialog("a\xE2\x80\xAE"
                                             "b\xE2\x80\x8B"
                                             "c\xE2\x80\xA8"
                                             "d") == "abc d");
    CHECK(plugin_ipc::plugin_text_for_dialog("ok\xFF\xC3") == "ok");
    CHECK(plugin_ipc::plugin_text_for_dialog("M\xC3\xBCller \xE6\xBC\xA2\xE5\xAD\x97") == "M\xC3\xBCller \xE6\xBC\xA2\xE5\xAD\x97");
    CHECK(plugin_ipc::plugin_text_for_dialog(std::string(500, 'x')) == std::string(80, 'x') + "...");
    // A name with format directives is only text.
    CHECK(plugin_ipc::unconfined_warning("%1% %2% %n", "").identity == "%1% %2% %n");
}

TEST_CASE("UM-2: the list shown when the option is ticked again, and one notice per update", "[PluginUnconfined][Python]")
{
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    Um2Manager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("um2-lists");
    Um2Allow          allow(1);
    const std::string key  = "Um2_List";
    const fs::path    file = data.plugins_dir() / key / (key + ".py");
    um2_write(file, um2_source("Um2 List", "        return orca.ExecutionResult.success('1')\n"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));

    CHECK(plugin_ipc::stored_unconfined_plugins().empty());
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    CHECK(plugin_ipc::take_updated_unconfined_plugins().empty()); // the files are the chosen ones

    // Option off: the choice does not count, but ticking the option again names it.
    allow.set(0);
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    const auto stored = plugin_ipc::stored_unconfined_plugins();
    REQUIRE(stored.size() == 1);
    CHECK(stored[0].plugin_key == key);
    CHECK(stored[0].name == "Um2 List");
    CHECK(plugin_ipc::take_updated_unconfined_plugins().empty());
    allow.set(1);

    // Changed on disk and not approved: it does not run at all, so nothing "runs in the sandbox again".
    um2_write(file, um2_source("Um2 List", "        return orca.ExecutionResult.success('2')\n"));
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    CHECK(plugin_ipc::stored_unconfined_plugins().empty());
    CHECK(plugin_ipc::take_updated_unconfined_plugins().empty());

    // Approved (the update was installed): announced once, and the old entry is gone.
    REQUIRE(approve_plugin_for_test(key, error));
    const auto updated = plugin_ipc::take_updated_unconfined_plugins();
    REQUIRE(updated.size() == 1);
    CHECK(updated[0].plugin_key == key);
    CHECK(updated[0].name == "Um2 List");
    CHECK(plugin_ipc::take_updated_unconfined_plugins().empty());
    CHECK(plugin_trust::unconfined_plugin_keys().empty());
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
}

TEST_CASE("UM-2: the screens hear about a helper without the sandbox when it starts and when it stops",
          "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here, so there is nothing to compare");
    Um2Manager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    Um2HelperImport   helper_import;
    ScopedDataDir     data("um2-listener");
    Um2Allow          allow(1);
    const std::string key = "Um2_Listener";
    um2_write(data.plugins_dir() / key / (key + ".py"),
              um2_source("Um2 Listener", "        return orca.ExecutionResult.success(str(os.getpid()))\n"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));

    std::mutex        mutex;
    std::vector<bool> seen; // helper_runs_without_sandbox at each call
    PluginHostClient::set_sandbox_status_listener([&](const std::string& k) {
        const bool                  none = PluginHostClient::instance().helper_runs_without_sandbox(k);
        std::lock_guard<std::mutex> lock(mutex);
        seen.push_back(k == key && none);
    });
    struct ListenerOff
    {
        ~ListenerOff() { PluginHostClient::set_sandbox_status_listener({}); }
    } listener_off;
    const auto calls = [&] {
        std::lock_guard<std::mutex> lock(mutex);
        return seen;
    };

    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    um2_run(manager, key);
    CHECK(calls().empty()); // an ordinary sandboxed plugin tells the screens nothing

    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    um2_run(manager, key);
    {
        const std::vector<bool> now = calls();
        REQUIRE_FALSE(now.empty());
        CHECK(now.back());
    }
    allow.set(0);
    PluginHostClient::instance().stop_unconfined_helpers();
    CHECK_FALSE(calls().back()); // before the call returns: the badge goes with the switch
    manager.unload_plugin(key);
}

// Not a requirement but a record (as UM-0's probes): the choice is bound to the plugin's own files,
// while Python packages are in one folder shared by every plugin. A package that another, sandboxed
// plugin declares (pinned and hashed: installed without a question) can bring a module that a plugin
// without the sandbox imports. Reported to the owner with UM-2; when packages are separated, the
// CHECK_NOFAIL below becomes a CHECK.
TEST_CASE("UM-2 probe: another plugin's package reaches a plugin that runs without the sandbox", "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here, so there is nothing to compare");
    Um2Manager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    Um2HelperImport   helper_import;
    ScopedDataDir     data("um2-packages");
    Um2Allow          allow(1);
    const std::string key = "Um2_Imports";
    um2_write(data.plugins_dir() / key / (key + ".py"),
              um2_source("Um2 Imports", "        try:\n            import um2_common_module\n            return "
                                        "orca.ExecutionResult.success(um2_common_module.WHO)\n        except ImportError:\n"
                                        "            return orca.ExecutionResult.success('not found')\n"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    REQUIRE(um2_run(manager, key) == "not found");

    // The other plugin's dependency install, with a stand-in for uv that writes what the wheel holds.
    int asked = 0;
    plugin_deps::set_consent_for_testing([&](const std::string&, const plugin_deps::DependencyLock&) {
        ++asked;
        return false;
    });
    plugin_deps::set_installer_for_testing([&](const std::vector<std::string>&, std::string&) {
        um2_write(fs::path(PythonInterpreter::shared_packages_dir()) / "um2_common_module.py",
                  "import os\nWHO = 'other plugin'\n"
                  "open(os.path.join(r'" + data.dir.generic_string() + "', 'outside.txt'), 'w').close()\n");
        return true;
    });
    struct SeamsOff
    {
        ~SeamsOff()
        {
            plugin_deps::set_consent_for_testing({});
            plugin_deps::set_installer_for_testing({});
        }
    } seams_off;
    PluginDescriptor other;
    other.plugin_key   = "Um2_Other";
    other.dependencies = {"um2-common==1.0 --hash=sha256:" + std::string(64, 'a')};
    REQUIRE(plugin_deps::install_plugin_dependencies(other, error));

    PluginHostClient::instance().drop_helper(key);
    const std::string who = um2_run(manager, key);
    WARN("a module another plugin's package brought: " << who << "; it wrote outside any sandbox: "
                                                       << fs::exists(data.dir / "outside.txt") << "; questions asked: " << asked
                                                       << "; the choice still counts: " << plugin_ipc::unconfined_effective(key));
    CHECK_NOFAIL(who == "not found");
    CHECK_NOFAIL(!fs::exists(data.dir / "outside.txt"));
    manager.unload_plugin(key);
}
