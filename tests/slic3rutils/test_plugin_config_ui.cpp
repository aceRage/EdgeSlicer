// Owner hand test of OrcaBricks on plugon2 (2026-12-01), feat/plugins-config-ui:
//  1. capability configuration: global defaults (Home > Plugins > Config) and per-preset
//     overrides (Process > Others > Plugin Configuration), and a hosted capability's
//     get_config()/save_config() reaching EdgeSlicer's store (it read "{}" in the helper before);
//  2. a hosted plugin's notification action ("Show bricks") reaching its on_click after another
//     plugin ran (the click used to be dropped silently);
//  3. orca_plugins/dependency_locks (#1261) is not a plugin package.
// Only the fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginConfig.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include <libslic3r/Preset.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/PrintConfig.hpp>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-cfgui-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct ScopedBundle
{
    explicit ScopedBundle(const PresetBundle* bundle) { set_active_preset_bundle_for_testing(bundle); }
    ~ScopedBundle() { set_active_preset_bundle_for_testing(nullptr); }
};

struct ScopedNotificationSink
{
    explicit ScopedNotificationSink(PluginHostUi::NotificationSink sink) { PluginHostUi::set_notification_sink_for_testing(std::move(sink)); }
    ~ScopedNotificationSink() { PluginHostUi::set_notification_sink_for_testing(nullptr); }
};

fs::path write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
    return plugin_dir;
}

bool load_and_wait(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(150), error);
}

ScriptCompletion run_script(PluginManager& manager, const std::string& plugin_key, const std::string& cap)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, cap, [&](const ScriptCompletion& c) {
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

std::string field(const std::string& message, const std::string& key)
{
    const std::string tag = key + "=";
    const auto        at  = message.find(tag);
    if (at == std::string::npos)
        return std::string();
    const auto end = message.find('|', at);
    return message.substr(at + tag.size(), end == std::string::npos ? std::string::npos : end - at - tag.size());
}

// A pipeline capability with a config UI (as OrcaBricks) next to a script.
const char* const CONFIG_FIXTURE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Config UI Fixture"
# version = "1.2"
# type = "slicing-pipeline"
# ///
import orca

class Bricks(orca.slicing.SlicingPipelineCapabilityBase):
    def get_name(self):
        return "Fixture Bricks"
    def has_config_ui(self):
        return True
    def get_config_ui(self):
        return "<p>fixture config</p>"
    def get_default_config(self):
        return {"height": 10}
    def execute(self, ctx):
        return orca.ExecutionResult.success()

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Bricks)
)PY";

// Hosted: reads its config through EdgeSlicer and saves what it saw.
const char* const HOSTED_CONFIG_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Hosted Config Probe"
# version = "2.0"
# type = "script"
# ///
import json, orca

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "CfgProbe"
    def execute(self):
        seen = self.get_config()
        version = self.get_config_version()
        ok = self.save_config(json.dumps({"seen": json.loads(seen)}))
        return orca.ExecutionResult.success("cfg=%s|version=%s|saved=%s" % (seen, version, ok))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";

// Hosted: a notification with an action; the action counts its clicks in module state.
std::string notify_plugin_source(const std::string& name, const std::string& cap)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import os, orca

CLICKS = 0

def on_click():
    global CLICKS
    CLICKS += 1
    return True

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return ")PY" + cap + R"PY("
    def execute(self):
        ui = orca.host.ui
        if CLICKS == 0:
            ui.push_notification(ui.NotificationLevel.RegularNotificationLevel, "Bricks built", hyper_text="Show bricks", on_click=on_click)
        return orca.ExecutionResult.success("pid=%d|clicks=%d" % (os.getpid(), CLICKS))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

std::string plain_plugin_source(const std::string& name, const std::string& cap)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import os, orca

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return ")PY" + cap + R"PY("
    def execute(self):
        return orca.ExecutionResult.success("pid=%d" % os.getpid())

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

} // namespace

// ---- 3. reserved folders ----------------------------------------------------------------------

TEST_CASE("Plugin scan: EdgeSlicer's own folders under orca_plugins are not plugin packages", "[PluginConfigUi]")
{
    for (const char* name : {"dependency_locks", "Dependency_Locks", "plugin_data", "_subscribed"}) {
        INFO(name);
        CHECK(is_reserved_plugin_directory_name(name));
        CHECK(is_ignored_plugin_directory(fs::path("orca_plugins") / name));
        // Never an install target either: a wheel or catalog id of that name would replace the folder.
        CHECK_FALSE(is_valid_plugin_id(name));
    }
    CHECK_FALSE(is_reserved_plugin_directory_name("OrcaBricks_any.py"));
    CHECK(is_valid_plugin_id("dependency_locks_viewer"));

    ScopedDataDir data_dir_guard("plugin-cfgui-scan");
    const fs::path locks = data_dir_guard.plugins_dir() / PLUGIN_DEPENDENCY_LOCKS_DIR;
    fs::create_directories(locks);
    std::ofstream((locks / "Some_plugin.json").string()) << "{}";
    write_plugin(data_dir_guard, "Plain_Fixture", plain_plugin_source("Plain Fixture", "PlainProbe"));

    std::string                         error;
    const std::vector<PluginDescriptor> found = discover_plugin_packages({data_dir_guard.plugins_dir().string()}, error);
    bool                                plain = false;
    for (const PluginDescriptor& d : found) {
        INFO(d.plugin_root);
        CHECK(fs::path(d.plugin_root).filename().string() != PLUGIN_DEPENDENCY_LOCKS_DIR);
        if (d.plugin_key == "Plain_Fixture")
            plain = true;
    }
    CHECK(plain);
}

// ---- 1. per-preset overrides --------------------------------------------------------------------

TEST_CASE("Plugin Configuration: a preset override round-trips through a saved process preset", "[PluginConfigUi]")
{
    ScopedDataDir                   data_dir_guard("plugin-cfgui-preset");
    const PresetPluginConfigService service;
    const PluginCapabilityId        bricks{PluginCapabilityType::SlicingPipeline, "Fixture Bricks", "Config_Fixture"};
    const PluginCapabilityId        other{PluginCapabilityType::SlicingPipeline, "Other", "Config_Fixture"};

    // The dialog's working copy: set two overrides, re-saving the same value changes nothing.
    CapabilityConfigDocument overrides;
    REQUIRE(service.set_preset_override(overrides, bricks, json{{"height", 12}, {"style", "classic"}}).changed);
    REQUIRE(service.set_preset_override(overrides, other, json{{"x", 1}}).changed);
    CHECK_FALSE(service.set_preset_override(overrides, bricks, json{{"height", 12}, {"style", "classic"}}).changed);
    const std::string text = serialize_plugin_overrides(overrides);
    REQUIRE_FALSE(text.empty());

    // Into a process preset (JSON inside JSON), saved and loaded the way user presets are.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"Fixture Bricks", "Other"}));
    config.set_key_value("print_plugin_config_overrides", new ConfigOptionString(text));
    const std::string file = (data_dir_guard.dir / "My process.json").string();
    REQUIRE(config.save_to_json(file, "My process", "User", "2.4.9.9"));

    DynamicPrintConfig                 loaded = DynamicPrintConfig::full_print_config();
    std::map<std::string, std::string> key_values;
    std::string                        reason;
    loaded.load_from_json(file, ForwardCompatibilitySubstitutionRule::Disable, key_values, reason);
    const std::string loaded_text = loaded.opt_string("print_plugin_config_overrides");
    CHECK(json::parse(loaded_text) == json::parse(text));

    CapabilityConfigDocument parsed;
    std::string              error;
    REQUIRE(parse_plugin_overrides(loaded_text, parsed, error));
    const EffectiveCapabilityConfig effective = service.get_effective_config(parsed, bricks);
    CHECK(effective.has_preset_override);
    CHECK(effective.config == json({{"height", 12}, {"style", "classic"}}));

    // "Restore defaults" in the preset dialog drops the override: back to the global layer.
    REQUIRE(service.remove_preset_override(parsed, bricks).changed);
    CHECK_FALSE(service.get_effective_config(parsed, bricks).has_preset_override);

    // Unpicking a pipeline plugin prunes its override (Tab::on_value_change, as in Orca).
    loaded.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"Fixture Bricks"}));
    REQUIRE(prune_stale_plugin_overrides(loaded, "print_plugin_config_overrides"));
    CapabilityConfigDocument pruned;
    REQUIRE(parse_plugin_overrides(loaded.opt_string("print_plugin_config_overrides"), pruned, error));
    CHECK(pruned.contains(bricks));
    CHECK_FALSE(pruned.contains(other));

    // Text we cannot read is refused (the dialog goes read-only), never silently replaced.
    CapabilityConfigDocument bad;
    CHECK_FALSE(parse_plugin_overrides("{not json", bad, error));
    CHECK_FALSE(error.empty());

    // The Configure... row exists for process presets, as a plugin_config button.
    const ConfigOptionDef* def = print_config_def.get("print_plugin_config_overrides");
    REQUIRE(def != nullptr);
    CHECK(def->gui_type == ConfigOptionDef::GUIType::plugin_config);
    CHECK(std::string(Preset::plugin_overrides_key(Preset::TYPE_PRINT)) == "print_plugin_config_overrides");
}

TEST_CASE("Capability config host call: global store, the edited preset's override, only the caller's capabilities",
          "[PluginConfigUi][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir data_dir_guard("plugin-cfgui-rpc");
    write_plugin(data_dir_guard, "Config_Fixture", CONFIG_FIXTURE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Config_Fixture", error));

    const PluginCapabilityId id{PluginCapabilityType::SlicingPipeline, "Fixture Bricks", "Config_Fixture"};
    REQUIRE(manager.get_plugin_capability(id, false));
    const json get{{"op", "get"}, {"name", id.name}, {"type", "slicing-pipeline"}};

    // First load seeds the plugin's get_default_config() as the global config.
    CHECK(handle_capability_config_call("Config_Fixture", get).at("config") == json{{"height", 10}});

    // Global defaults (Home > Plugins > Config), stamped with the running version.
    REQUIRE(manager.get_config().store_capability_config(id, json{{"height", 8}}));
    json reply = handle_capability_config_call("Config_Fixture", get);
    CHECK(reply.at("config") == json{{"height", 8}});
    CHECK(reply.at("version") == "1.2");
    CHECK(reply.at("preset_override") == false);

    // The edited process preset overrides it (Process > Plugin Configuration).
    PresetBundle             bundle;
    CapabilityConfigDocument overrides;
    REQUIRE(PresetPluginConfigService().set_preset_override(overrides, id, json{{"height", 14}}).ok);
    bundle.prints.get_edited_preset().config.set_key_value("print_plugin_config_overrides",
                                                           new ConfigOptionString(serialize_plugin_overrides(overrides)));
    {
        ScopedBundle active(&bundle);
        reply = handle_capability_config_call("Config_Fixture", get);
        CHECK(reply.at("config") == json{{"height", 14}});
        CHECK(reply.at("preset_override") == true);

        // save_config() writes the global store, as in-process; the preset keeps its override.
        reply = handle_capability_config_call("Config_Fixture",
                                              json{{"op", "save"}, {"name", id.name}, {"type", "slicing-pipeline"}, {"config", {{"height", 9}}}});
        CHECK(reply.at("ok") == true);
        CHECK(manager.get_config().get_config(id)->config == json{{"height", 9}});
        CHECK(handle_capability_config_call("Config_Fixture", get).at("config") == json{{"height", 14}});
    }
    CHECK(handle_capability_config_call("Config_Fixture", get).at("config") == json{{"height", 9}});

    // Another plugin's key, a name the plugin never registered, bad arguments: refused.
    CHECK_THROWS(handle_capability_config_call("Someone_Else", get));
    CHECK_THROWS(handle_capability_config_call("Config_Fixture", json{{"op", "get"}, {"name", "Made Up"}, {"type", "slicing-pipeline"}}));
    CHECK_THROWS(handle_capability_config_call("Config_Fixture", json{{"op", "delete"}, {"name", id.name}, {"type", "slicing-pipeline"}}));
    CHECK_THROWS(handle_capability_config_call("Config_Fixture", json::array()));
    CHECK_THROWS(handle_capability_config_call("Config_Fixture", json{{"op", "save"}, {"name", id.name}, {"type", "slicing-pipeline"}}));

    // Routed as a host call (refused here only for the missing audit context, not as unknown).
    plugin_ipc::HostCall call;
    call.plugin_key = "Config_Fixture";
    call.method     = k_method_capability_config;
    call.args       = get;
    const plugin_ipc::HostResult routed = plugin_ipc::handle_host_call(call);
    CHECK_FALSE(routed.ok);
    CHECK(routed.error.find("unknown host method") == std::string::npos);

    // The Config window's payload: the capability is configurable, with its own UI.
    const json caps = PluginConfig::capabilities_payload({id});
    REQUIRE(caps.size() == 1);
    CHECK(caps[0].at("has_config_ui") == true);
    CHECK(caps[0].at("type_key") == "slicing-pipeline");
    manager.unload_plugin("Config_Fixture");
}

TEST_CASE("Hosted capability: get_config()/save_config() in the helper reach EdgeSlicer's store",
          "[PluginConfigUi][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-cfgui-hosted");
    write_plugin(data_dir_guard, "CfgUi_Hosted", HOSTED_CONFIG_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "CfgUi_Hosted", error));

    const PluginCapabilityId id{PluginCapabilityType::Script, "CfgProbe", "CfgUi_Hosted"};
    REQUIRE(manager.get_config().store_capability_config(id, json{{"mode", "global"}}));

    const ScriptCompletion done = run_script(manager, "CfgUi_Hosted", "CfgProbe");
    INFO(done.error);
    INFO(done.result.message);
    REQUIRE(done.error.empty());
    CHECK(json::parse(field(done.result.message, "cfg")) == json{{"mode", "global"}});
    CHECK(field(done.result.message, "version") == "2.0");
    CHECK(field(done.result.message, "saved") == "True");
    const auto stored = manager.get_config().get_config(id);
    REQUIRE(stored.has_value());
    CHECK(stored->config == json{{"seen", {{"mode", "global"}}}});
    manager.unload_plugin("CfgUi_Hosted");
}

// ---- 2. notification actions ----------------------------------------------------------------

TEST_CASE("Hosted notification action: the click reaches on_click after another plugin ran",
          "[PluginConfigUi][PluginUiBridge][PluginIpc][Python][spawn]")
{
    // Owner hand test 2026-12-01: OrcaBricks' "Show bricks" did nothing. An event listener took
    // the only helper after the export and the click was dropped without a log line.
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    std::mutex            mutex;
    std::function<void()> click;
    std::string           label;
    ScopedNotificationSink sink([&](int, const std::string&, const std::string& hypertext, std::function<void()> on_click) {
        std::lock_guard<std::mutex> lock(mutex);
        label = hypertext;
        click = std::move(on_click);
    });

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-cfgui-notify");
    write_plugin(data_dir_guard, "Notify_A", notify_plugin_source("Notify A", "NotifyProbe"));
    write_plugin(data_dir_guard, "Notify_B", plain_plugin_source("Notify B", "OtherProbe"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Notify_A", error));
    REQUIRE(load_and_wait(manager, "Notify_B", error));

    const std::string a1 = run_script(manager, "Notify_A", "NotifyProbe").result.message;
    REQUIRE_FALSE(field(a1, "pid").empty());
    std::function<void()> do_click;
    {
        std::lock_guard<std::mutex> lock(mutex);
        do_click = click;
        CHECK(label == "Show bricks");
    }
    REQUIRE(do_click);
    CHECK(PluginHostUi::hosted_pending_click_count("Notify_A") == 1);

    // Another plugin needs the only plain helper: A's is parked, not stopped.
    const std::string b1 = run_script(manager, "Notify_B", "OtherProbe").result.message;
    CHECK(field(b1, "pid") != field(a1, "pid"));

    do_click(); // the person clicks "Show bricks"
    const std::string a2 = run_script(manager, "Notify_A", "NotifyProbe").result.message;
    CHECK(field(a2, "pid") == field(a1, "pid"));
    CHECK(field(a2, "clicks") == "1");
    CHECK(PluginHostUi::hosted_pending_click_count("Notify_A") == 0);

    manager.unload_plugin("Notify_A");
    manager.unload_plugin("Notify_B");
}
