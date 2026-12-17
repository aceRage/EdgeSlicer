// Owner go 2026-12-01 (PR A, feat/plugins-picker-pages):
//  - the plugin picker field for slicing_pipeline_plugin (logic and the whole-list dirty check);
//  - orca.pages import compatibility: a plugin that subclasses Orca 2.5's
//    orca.pages.PagesPluginCapabilityBase still imports, its page is accepted, and its script still
//    registers and runs, in-process and in the sandboxed helper. In-process pages stay inert (logged);
//    a hosted page brings its HTML with it and becomes a main-window tab (test_plugin_page_tabs.cpp,
//    2026-12-03). Only the fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPickerLogic.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/PythonPluginBridge.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp>

#include <libslic3r/Preset.hpp>
#include <libslic3r/PrintConfig.hpp>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/embed.h>

#include <boost/filesystem.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace py = pybind11;
using plugin_ipc::PluginHostClient;
using plugin_picker::CapabilityRow;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-pages-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

// The test run imports fixtures in-process (slic3rutils_tests_main.cpp); the hosted cases switch
// to the production placement, the helper.
struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// A page (Orca 2.5 API) next to a script, as in about 60 catalog plugins.
const char* const PAGE_AND_SCRIPT_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Pages Stub Fixture"
# description = "orca.pages compatibility fixture"
# author = "tests"
# version = "1.0"
# type = "script"
# ///
import orca

class Dashboard(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "Fixture Dashboard"
    def get_icon(self):
        return ""
    def get_ui(self):
        return "<html><body>page</body></html>"
    def on_message(self, data):
        self.post_message({"echo": data})

class Hello(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Hello"
    def execute(self):
        return orca.ExecutionResult.success("script-ran")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Dashboard)
        orca.register_capability(Hello)
)PY";

// The page class itself fails; the script must still register.
const char* const BROKEN_PAGE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Broken Page Fixture"
# type = "script"
# ///
import orca

class Broken(orca.pages.PagesPluginCapabilityBase):
    def __init__(self):
        raise RuntimeError("page constructor failed on purpose")
    def get_name(self):
        return "Broken"
    def get_ui(self):
        return ""

class Hello(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Hello"
    def execute(self):
        return orca.ExecutionResult.success("script-ran")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Broken)
        orca.register_capability(Hello)
)PY";

// Nothing but a page: it loads as one inert Pages capability (the decision for pages-only plugins).
const char* const PAGE_ONLY_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Page Only Fixture"
# type = "pages"
# ///
import orca

class OnlyPage(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "Only Page"
    def get_ui(self):
        return "<p>x</p>"

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(OnlyPage)
)PY";

fs::path write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
    out.close();
    return plugin_dir;
}

bool load_and_wait(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(150), error);
}

ScriptCompletion wait_for_script(PluginManager& manager, const std::string& plugin_key, const std::string& cap_name)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, cap_name, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(90), [&] { return done; }));
    return completion;
}

void check_page_and_script(PluginManager& manager, const std::string& key, bool expect_hosted)
{
    const auto caps = manager.get_plugin_capabilities(key, PluginCapabilityType::Unknown, false);
    REQUIRE(caps.size() == 2);
    auto page = manager.get_plugin_capability({PluginCapabilityType::Pages, "Fixture Dashboard", key}, false);
    REQUIRE(page);
    CHECK(page->type() == PluginCapabilityType::Pages);
    auto script = manager.get_plugin_capability({PluginCapabilityType::Script, "Hello", key}, false);
    REQUIRE(script);
    CHECK((plugin_import::as_hosted(script.get()) != nullptr) == expect_hosted);

    const ScriptCompletion hello = wait_for_script(manager, key, "Hello");
    INFO(hello.error);
    CHECK(hello.error.empty());
    CHECK(hello.result.message == "script-ran");
}

} // namespace

// ---- Picker logic ------------------------------------------------------------------------

TEST_CASE("Picker: lists enabled capabilities of the field's type, sorted, without the ones already picked", "[PluginPicker]")
{
    const std::vector<CapabilityRow> rows = {
        {"key_b", "Plugin B", "Zeta", PluginCapabilityType::SlicingPipeline, true},
        {"key_a", "Plugin A", "Alpha", PluginCapabilityType::SlicingPipeline, true},
        {"key_c", "", "Disabled One", PluginCapabilityType::SlicingPipeline, false},
        {"key_d", "Plugin D", "A Script", PluginCapabilityType::Script, true},
        {"key_e", "Plugin E", "Middle", PluginCapabilityType::SlicingPipeline, true},
        {"key_f", "Plugin F", "Alpha", PluginCapabilityType::SlicingPipeline, true}, // same name, later key
    };

    const auto choices = plugin_picker::choices_for(rows, PluginCapabilityType::SlicingPipeline, {"Middle"});
    REQUIRE(choices.size() == 2);
    CHECK(choices[0].name == "Alpha");
    CHECK(choices[0].plugin_key == "key_a");
    CHECK(choices[0].description == "Plugin A");
    CHECK(choices[0].label == "Alpha \xE2\x80\x94 Plugin A");
    CHECK(choices[1].name == "Zeta");

    CHECK(plugin_picker::choices_for(rows, PluginCapabilityType::Unknown, {}).empty());
    CHECK(plugin_picker::choices_for({}, PluginCapabilityType::SlicingPipeline, {}).empty());
    // An empty package name falls back to the plugin key.
    const std::vector<CapabilityRow> unnamed = {{"key_x", "", "X", PluginCapabilityType::SlicingPipeline, true}};
    CHECK(plugin_picker::choices_for(unnamed, PluginCapabilityType::SlicingPipeline, {})[0].description == "key_x");
}

TEST_CASE("Picker: a stored value shows whether it still resolves", "[PluginPicker]")
{
    const std::vector<CapabilityRow> rows = {
        {"key_a", "Plugin A", "Alpha", PluginCapabilityType::SlicingPipeline, true},
        {"key_c", "Plugin C", "Off", PluginCapabilityType::SlicingPipeline, false},
    };
    CHECK(plugin_picker::display_value(rows, PluginCapabilityType::SlicingPipeline, "Alpha") == "Alpha \xE2\x80\x94 Plugin A");
    CHECK(plugin_picker::display_value(rows, PluginCapabilityType::SlicingPipeline, "Off") == "Off (disabled)");
    CHECK(plugin_picker::display_value(rows, PluginCapabilityType::SlicingPipeline, "Gone") == "Gone (not installed)");
    CHECK(plugin_picker::display_value(rows, PluginCapabilityType::Script, "Alpha") == "Alpha (not installed)");
    CHECK(plugin_picker::display_value(rows, PluginCapabilityType::SlicingPipeline, "").empty());
}

TEST_CASE("Picker: list edits keep the values unique and never store an empty name", "[PluginPicker]")
{
    std::vector<std::string> values;
    CHECK(plugin_picker::add_value(values, "A"));
    CHECK_FALSE(plugin_picker::add_value(values, "A"));
    CHECK_FALSE(plugin_picker::add_value(values, ""));
    CHECK(plugin_picker::add_value(values, "B"));
    REQUIRE(values == std::vector<std::string>{"A", "B"});

    CHECK_FALSE(plugin_picker::replace_value(values, 0, "B")); // would duplicate row 1
    CHECK_FALSE(plugin_picker::replace_value(values, 5, "C"));
    CHECK(plugin_picker::replace_value(values, 0, "C"));
    REQUIRE(values == std::vector<std::string>{"C", "B"});

    CHECK_FALSE(plugin_picker::remove_value(values, 2));
    CHECK(plugin_picker::remove_value(values, 0));
    CHECK(plugin_picker::remove_value(values, 0));
    CHECK(values.empty());

    std::vector<std::string> messy = {"", "A", "A", "", "B"};
    plugin_picker::normalize_values(messy);
    CHECK(messy == std::vector<std::string>{"A", "B"});
}

TEST_CASE("Picker: adding or removing a pipeline plugin marks the process preset changed", "[PluginPicker]")
{
    Preset reference(Preset::TYPE_PRINT, "reference");
    reference.config = DynamicPrintConfig::full_print_config();
    Preset edited(Preset::TYPE_PRINT, "edited");
    edited.config = reference.config;

    reference.config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"Alpha"}));
    edited.config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings());

    for (const bool deep : {false, true}) {
        DYNAMIC_SECTION("removed, deep_compare=" << deep)
        {
            const auto dirty = PresetCollection::dirty_options(&edited, &reference, deep);
            CHECK(std::find(dirty.begin(), dirty.end(), "slicing_pipeline_plugin") != dirty.end());
        }
        DYNAMIC_SECTION("added, deep_compare=" << deep)
        {
            const auto dirty = PresetCollection::dirty_options(&reference, &edited, deep);
            CHECK(std::find(dirty.begin(), dirty.end(), "slicing_pipeline_plugin") != dirty.end());
        }
    }
    edited.config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"Alpha"}));
    CHECK(PresetCollection::dirty_options(&edited, &reference, true).empty());
}

TEST_CASE("Picker: slicing_pipeline_plugin is a plugin picker over pipeline capabilities", "[PluginPicker]")
{
    const ConfigOptionDef* def = print_config_def.get("slicing_pipeline_plugin");
    REQUIRE(def != nullptr);
    CHECK(def->gui_type == ConfigOptionDef::GUIType::plugin_picker);
    CHECK(plugin_capability_type_from_string(def->plugin_type) == PluginCapabilityType::SlicingPipeline);
}

// ---- orca.pages compatibility ------------------------------------------------------------

TEST_CASE("Pages: orca.pages has Orca's base class; other names keep Edge's clear message", "[PluginPages][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    py::gil_scoped_acquire gil;
    (void) PythonPluginBridge::instance();
    py::module_ orca  = py::module_::import("orca");
    py::object  pages = orca.attr("pages");
    REQUIRE(py::hasattr(pages, "PagesPluginCapabilityBase"));
    py::object base = pages.attr("PagesPluginCapabilityBase");
    for (const char* method : {"get_ui", "get_icon", "on_message", "post_message", "get_name", "get_type"})
        CHECK(py::hasattr(base, method));
    try {
        (void) py::getattr(pages, "SomethingElse"); // .attr() is lazy; getattr resolves now
        FAIL("orca.pages.SomethingElse unexpectedly resolved");
    } catch (const py::error_already_set& error) {
        CHECK(std::string(error.what()).find("not available in this Edge build") != std::string::npos);
    }
}

TEST_CASE("Pages: a page plugin's script still loads and runs (in-process import)", "[PluginPages][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir data_dir_guard("plugin-pages-inproc");
    write_plugin(data_dir_guard, "Pages_Fixture", PAGE_AND_SCRIPT_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    std::string error;
    REQUIRE(load_and_wait(manager, "Pages_Fixture", error));
    check_page_and_script(manager, "Pages_Fixture", /*expect_hosted=*/false);
    manager.unload_plugin("Pages_Fixture");
}

TEST_CASE("Pages: a page that fails to construct is skipped, the script still registers", "[PluginPages][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir data_dir_guard("plugin-pages-broken");
    write_plugin(data_dir_guard, "Broken_Page", BROKEN_PAGE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    std::string error;
    REQUIRE(load_and_wait(manager, "Broken_Page", error));
    const auto caps = manager.get_plugin_capabilities("Broken_Page", PluginCapabilityType::Unknown, false);
    REQUIRE(caps.size() == 1);
    CHECK(caps.front()->type() == PluginCapabilityType::Script);
    const ScriptCompletion hello = wait_for_script(manager, "Broken_Page", "Hello");
    CHECK(hello.result.message == "script-ran");
    manager.unload_plugin("Broken_Page");
}

TEST_CASE("Pages: a pages-only plugin loads as one inert page capability", "[PluginPages][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir data_dir_guard("plugin-pages-only");
    write_plugin(data_dir_guard, "Page_Only", PAGE_ONLY_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    std::string error;
    REQUIRE(load_and_wait(manager, "Page_Only", error));
    const auto caps = manager.get_plugin_capabilities("Page_Only", PluginCapabilityType::Unknown, false);
    REQUIRE(caps.size() == 1);
    CHECK(caps.front()->type() == PluginCapabilityType::Pages);
    CHECK(caps.front()->name() == "Only Page");
    manager.unload_plugin("Page_Only");
}

TEST_CASE("Pages: in the sandboxed helper the page crosses the wire and the script runs there", "[PluginPages][PluginIpc][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-pages-hosted");
    write_plugin(data_dir_guard, "Pages_Hosted", PAGE_AND_SCRIPT_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    PluginHostClient::reset_spawn_count_for_testing();
    std::string error;
    REQUIRE(load_and_wait(manager, "Pages_Hosted", error));
    CHECK(PluginHostClient::spawn_count() >= 1);
    check_page_and_script(manager, "Pages_Hosted", /*expect_hosted=*/true);
    // The page's HTML (get_ui() in the helper) came back with the capability list.
    auto page = manager.get_plugin_capability({PluginCapabilityType::Pages, "Fixture Dashboard", "Pages_Hosted"}, false);
    REQUIRE(page);
    const plugin_import::HostedCapability* hosted = plugin_import::as_hosted(page.get());
    REQUIRE(hosted != nullptr);
    CHECK(hosted->hosted_info().page_ui == "<html><body>page</body></html>");
    manager.unload_plugin("Pages_Hosted");
}
