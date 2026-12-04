// Host app RPC (2026-12-01): a plugin in edge-plugin-host reads orca.host.model(),
// orca.host.preset_bundle(), app_info() and gl_info() from EdgeSlicer over the host channel. The
// snapshots are built from the live model / preset bundle (here the test seams), cross as plain
// JSON and are read back through the Hosted* classes. Owner report: the Orca Inspector plugin
// showed "OrcaSlicer application is not initialized" when hosted. Only fixture plugins written
// here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Model.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostBindings.hpp>
#include <slic3r/plugin/host/PluginHostSnapshot.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-app-rpc-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct LiveSeams
{
    LiveSeams(Model* model, PresetBundle* bundle)
    {
        host_bindings::set_live_model_for_testing(model);
        host_bindings::set_live_preset_bundle_for_testing(bundle);
    }
    ~LiveSeams()
    {
        host_bindings::set_live_model_for_testing(nullptr);
        host_bindings::set_live_preset_bundle_for_testing(nullptr);
    }
};

// One object "Cube" (10 x 20 x 30, layer_height 0.12 and a print-host key in its config), two
// copies, the second not printable.
void fill_model(Model& model)
{
    ModelObject* object = model.add_object();
    object->name        = "Cube";
    object->module_name = "Kit/Parts";
    ModelVolume* volume = object->add_volume(make_cube(10., 20., 30.));
    volume->name        = "Body";
    object->config.set_key_value("layer_height", new ConfigOptionFloat(0.12));
    object->config.set_key_value("printhost_apikey", new ConfigOptionString("SECRET-KEY"));
    object->add_instance()->set_offset(Vec3d(5., 6., 0.));
    ModelInstance* second = object->add_instance();
    second->set_offset(Vec3d(50., 6., 0.));
    second->printable = false;
}

// A loaded bundle (Elegoo system presets on the Orca filament library), as in the app: a bare
// PresetBundle() cannot build full_config().
struct TestBundle
{
    PresetBundle library;
    PresetBundle bundle;

    TestBundle()
    {
        const std::string profiles = (fs::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSilent);
        bundle.load_vendor_configs_from_json(profiles, "Elegoo", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                             &library);
        REQUIRE(bundle.printers.select_preset_by_name("Elegoo Centauri Carbon 0.4 nozzle", true));
        REQUIRE(bundle.prints.select_preset_by_name("0.12mm Fine @Elegoo CC 0.4 nozzle", true));
        REQUIRE(bundle.filaments.select_preset_by_name("Elegoo PLA @ECC", true));
        bundle.filament_presets = {"Elegoo PLA @ECC", "Elegoo PLA @ECC"};
    }
};

void add_secrets(PresetBundle& bundle)
{
    bundle.printers.get_edited_preset().config.set_key_value("printhost_apikey", new ConfigOptionString("SECRET-KEY"));
    bundle.printers.get_edited_preset().config.set_key_value("printhost_password", new ConfigOptionString("SECRET-PW"));
}

std::string app_plugin_source(const std::string& name)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import orca

def attempt(fn):
    try:
        return "ok:" + str(fn())
    except Exception as e:
        return type(e).__name__ + ":" + str(e)

def num(v):
    return ",".join("%g" % c for c in v)

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "AppProbe"
    def execute(self):
        m = orca.host.model()
        o = m.objects()[0]
        v = o.volume(0)
        b = orca.host.preset_bundle()
        printer = b.current_printer_preset()
        parts = [
            "type=" + type(m).__name__,
            "objects=%d" % m.object_count(),
            "name=" + o.name,
            "module=" + o.module_name,
            "facets=%d" % o.facets_count(),
            "instances=%d" % o.instance_count(),
            "printable1=%s" % o.instance(1).printable,
            "offset0=" + num(o.instance(0).offset()),
            "size=" + num(o.raw_mesh_bounding_box().size),
            "layer=" + str(o.config_value("layer_height")),
            "objsecret=" + str(o.config_value("printhost_apikey")),
            "vname=" + v.name,
            "vtype=" + v.type().name,
            "mesh=%d" % v.mesh().triangle_count(),
            "meshvol=%g" % round(v.mesh().volume()),
            "badobject=" + attempt(lambda: m.object(7)),
            "printer=" + printer.name,
            "printers=%d" % len(b.printers.preset_names()),
            "first=" + str(b.printers.find_preset(b.printers.preset_names()[0]) is not None),
            "byindex=" + b.filaments.preset(0).name,
            "missing=" + str(b.filaments.find_preset("No Such Preset")),
            "apikey=" + str(printer.config_value("printhost_apikey")),
            "password=" + str(b.full_config_value("printhost_password")),
            "full=" + str(b.full_config_value("layer_height")),
            "fullkeys=%d" % len(b.full_config_keys()),
            "slots=%d" % len(b.current_filament_presets()),
            "bundle_id=" + repr(printer.bundle_id) + "/" + str(printer.is_from_bundle()),
            "label=" + printer.label(),
            "write=" + attempt(lambda: orca.host.preset.process.update("layer_height", "0.3")),
            "plater=" + attempt(lambda: orca.host.plater()),
            "api=" + attempt(lambda: orca.host.app_info()["orca_api_version"]),
            "gl=" + str(orca.host.gl_info()),
            "selected=" + str(orca.host.selected_printer()),
        ]
        return orca.ExecutionResult.success("|".join(parts))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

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

ScriptCompletion run_probe(PluginManager& manager, const std::string& plugin_key, const std::string& cap)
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
    const std::string tag = "|" + key + "=";
    const std::string text = "|" + message;
    const auto        at  = text.find(tag);
    if (at == std::string::npos)
        return "<missing>";
    const auto end = text.find('|', at + 1);
    return text.substr(at + tag.size(), end == std::string::npos ? std::string::npos : end - at - tag.size());
}

} // namespace

TEST_CASE("Host app snapshots: the model carries what the orca.host Model accessors return", "[PluginHostAppRpc]")
{
    Model model;
    fill_model(model);
    const json snap = host_snapshot::model_json(model);

    REQUIRE(snap.at("objects").size() == 1);
    CHECK(snap.at("objects_omitted") == 0);
    const json& o = snap.at("objects")[0];
    CHECK(o.at("name") == "Cube");
    CHECK(o.at("module_name") == "Kit/Parts");
    CHECK(o.at("facets") == 12);
    CHECK(o.at("id") == model.objects[0]->id().id);
    REQUIRE(o.at("instances").size() == 2);
    CHECK(o.at("instances")[0].at("printable") == true);
    CHECK(o.at("instances")[1].at("printable") == false);
    CHECK(o.at("instances")[0].at("offset") == json::array({5., 6., 0.}));
    CHECK(o.at("instances")[0].at("matrix").size() == 16);
    CHECK(o.at("raw_bbox").at("defined") == true);
    CHECK(o.at("config").at("layer_height") == "0.12");
    // A print-host credential never leaves EdgeSlicer, wherever it sits.
    CHECK_FALSE(o.at("config").contains("printhost_apikey"));
    CHECK(snap.dump().find("SECRET-KEY") == std::string::npos);
    REQUIRE(o.at("volumes").size() == 1);
    const json& v = o.at("volumes")[0];
    CHECK(v.at("name") == "Body");
    CHECK(v.at("type") == static_cast<int>(ModelVolumeType::MODEL_PART));
    CHECK(v.at("model_part") == true);
    CHECK(v.at("manifold") == true);
    CHECK(v.at("volume").get<double>() == Approx(6000.));
    // No mesh in the model snapshot itself.
    CHECK_FALSE(v.contains("vertices"));

    Model empty;
    const json none = host_snapshot::model_json(empty);
    CHECK(none.at("objects").empty());
    CHECK(none.at("bbox").at("defined") == false);
}

TEST_CASE("Host app snapshots: a part's mesh crosses intact, and only while it exists", "[PluginHostAppRpc]")
{
    Model model;
    fill_model(model);
    const ModelObject* object = model.objects[0];
    const ModelVolume* volume = object->volumes[0];
    const json         mesh   = host_snapshot::mesh_json(model, object->id().id, volume->id().id);
    CHECK(mesh.at("triangle_count") == 12);
    CHECK(mesh.at("vertex_count") == 8);

    const std::shared_ptr<TriangleMesh> back = host_snapshot::mesh_from_json(mesh);
    REQUIRE(back);
    CHECK(back->its.indices == volume->mesh().its.indices);
    CHECK(back->its.vertices == volume->mesh().its.vertices);
    CHECK(back->stats().volume == Approx(6000.));

    CHECK_THROWS_WITH(host_snapshot::mesh_json(model, object->id().id, 999999999),
                      Catch::Contains("no longer in the model"));
    CHECK_THROWS(host_snapshot::mesh_from_json(json{{"vertices", "%%%"}, {"triangles", ""}}));
    CHECK_THROWS(host_snapshot::mesh_from_json(json::array()));
    // A triangle that names a vertex the mesh does not have.
    json bad          = mesh;
    bad["vertices"]   = json(std::string());
    CHECK_THROWS_WITH(host_snapshot::mesh_from_json(bad), Catch::Contains("out of range"));
}

TEST_CASE("Host app snapshots: presets without credentials, other presets on demand", "[PluginHostAppRpc]")
{
    ScopedDataDir data_dir_guard("plugin-app-bundle");
    TestBundle    loaded;
    PresetBundle& bundle = loaded.bundle;
    add_secrets(bundle);

    CHECK(host_snapshot::is_secret_config_key("printhost_apikey"));
    CHECK(host_snapshot::is_secret_config_key("print_host"));
    CHECK(host_snapshot::is_secret_config_key("some_access_code"));
    CHECK_FALSE(host_snapshot::is_secret_config_key("layer_height"));
    CHECK_FALSE(host_snapshot::is_secret_config_key("filament_colour"));

    const json snap = host_snapshot::bundle_json(bundle);
    CHECK(snap.dump().find("SECRET-") == std::string::npos);
    for (const char* name : {"prints", "printers", "filaments", "sla_prints", "sla_materials"}) {
        INFO(name);
        const json& c = snap.at("collections").at(name);
        CHECK(c.at("size") == c.at("names").size());
        if (c.at("selected").is_object())
            CHECK(c.at("selected").at("name") == c.at("selected_name"));
        CHECK(c.at("edited").contains("config"));
    }
    CHECK(snap.at("collections").at("printers").at("edited").at("name") == bundle.printers.get_edited_preset().name);
    CHECK(snap.at("filament_slots").size() == bundle.filament_presets.size());
    const DynamicPrintConfig full = bundle.full_config();
    CHECK(snap.at("full_config").at("layer_height") == full.opt_serialize("layer_height"));
    CHECK_FALSE(snap.at("full_config").contains("printhost_apikey"));

    const std::string first = bundle.filaments.get_presets().front().name;
    json              found = host_snapshot::bundle_preset_json(bundle, json{{"collection", "filaments"}, {"name", first}});
    CHECK(found.at("found") == true);
    CHECK(found.at("preset").at("name") == first);
    found = host_snapshot::bundle_preset_json(bundle, json{{"collection", "filaments"}, {"index", 0}});
    CHECK(found.at("preset").at("name") == first);
    CHECK(host_snapshot::bundle_preset_json(bundle, json{{"collection", "filaments"}, {"name", "No Such Preset"}}).at("found") == false);
    CHECK_THROWS_AS(host_snapshot::bundle_preset_json(bundle, json{{"collection", "secrets"}, {"name", first}}), std::invalid_argument);
    CHECK_THROWS_AS(host_snapshot::bundle_preset_json(bundle, json{{"collection", "filaments"}, {"index", 100000}}), std::invalid_argument);
    CHECK_THROWS_AS(host_snapshot::bundle_preset_json(bundle, json{{"collection", "filaments"}}), std::invalid_argument);
}

TEST_CASE("Host app snapshots: local paths pass through the plugin's filter", "[PluginHostAppRpc]")
{
    json snap = {{"objects", json::array({{{"name", "A"}, {"input_file", "C:/secret/a.stl"}, {"config", {{"file", "kept"}}}}})},
                 {"collections", {{"printers", {{"selected", {{"file", "C:/presets/p.json"}, {"name", "P"}}}}}}},
                 {"filament_slots", json::array({nullptr, {{"file", "C:/presets/f.json"}}})}};
    host_snapshot::apply_path_filter(snap, [](const std::string& p) { return p.find("presets") != std::string::npos ? p : std::string(); });
    CHECK(snap["objects"][0]["input_file"] == "");
    CHECK(snap["objects"][0]["config"]["file"] == "kept"); // config values are not paths of the snapshot
    CHECK(snap["collections"]["printers"]["selected"]["file"] == "C:/presets/p.json");
    CHECK(snap["filament_slots"][1]["file"] == "C:/presets/f.json");
    CHECK(snap["objects"][0]["name"] == "A");
}

TEST_CASE("Host app RPC: read calls are checked and answered on the Edge side", "[PluginHostAppRpc][PluginIpc][Python][rpc][slow]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir data_dir_guard("plugin-app-rpc");
    write_plugin(data_dir_guard, "AppRpc_Direct", app_plugin_source("AppRpc Direct"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "AppRpc_Direct", error));

    Model model;
    fill_model(model);
    TestBundle    loaded;
    PresetBundle& bundle = loaded.bundle;
    add_secrets(bundle);

    plugin_ipc::HostCall call;
    call.plugin_key = "AppRpc_Direct";
    call.method     = "host.preset_bundle";

    // Outside the plugin's own run: refused before anything is read.
    {
        LiveSeams seams(&model, &bundle);
        const auto denied = plugin_ipc::handle_host_call(call);
        CHECK_FALSE(denied.ok);
        CHECK(denied.error.find("audit context") != std::string::npos);
    }

    ScopedPluginAuditContext audit("AppRpc_Direct", "AppProbe");
    // No plater in this process and no test seam: a clean refusal that says why.
    for (const char* m : {"host.model", "host.preset_bundle"}) {
        call.method       = m;
        const auto denied = plugin_ipc::handle_host_call(call);
        CHECK_FALSE(denied.ok);
        CHECK(denied.error.find("no plater") != std::string::npos);
    }

    LiveSeams seams(&model, &bundle);
    call.method          = "host.model";
    const auto model_ok  = plugin_ipc::handle_host_call(call);
    REQUIRE(model_ok.ok);
    CHECK(model_ok.value.at("objects")[0].at("name") == "Cube");

    call.method          = "host.preset_bundle";
    const auto bundle_ok = plugin_ipc::handle_host_call(call);
    REQUIRE(bundle_ok.ok);
    CHECK(bundle_ok.value.dump().find("SECRET-") == std::string::npos);

    call.method = "host.model.mesh";
    call.args   = json{{"object_id", model.objects[0]->id().id}, {"volume_id", model.objects[0]->volumes[0]->id().id}};
    CHECK(plugin_ipc::handle_host_call(call).ok);
    call.args = json{{"object_id", "1"}};
    auto bad  = plugin_ipc::handle_host_call(call);
    CHECK_FALSE(bad.ok);
    CHECK(bad.error.find("object_id and volume_id") != std::string::npos);

    call.method = "host.preset_bundle.preset";
    call.args   = json{{"collection", "printers"}, {"index", 0}};
    CHECK(plugin_ipc::handle_host_call(call).ok);
    call.args = json{{"collection", "../trust"}, {"name", "x"}};
    bad       = plugin_ipc::handle_host_call(call);
    CHECK_FALSE(bad.ok);
    CHECK(bad.error.find("unknown preset collection") != std::string::npos);

    call.method = "host.gl_info";
    call.args   = json::object();
    const auto gl = plugin_ipc::handle_host_call(call);
    REQUIRE(gl.ok);
    CHECK(gl.value.empty()); // no 3D view in a test

    // Writes are not host methods at all.
    for (const char* m : {"host.preset_bundle.update", "host.model.set", "host.preset.update"}) {
        call.method       = m;
        const auto denied = plugin_ipc::handle_host_call(call);
        CHECK_FALSE(denied.ok);
        CHECK(denied.error.find("unknown host method") != std::string::npos);
    }
    manager.unload_plugin("AppRpc_Direct");
}

TEST_CASE("Host app RPC: a hosted plugin reads the model and presets as in-process", "[PluginHostAppRpc][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-app-rpc-hosted");
    write_plugin(data_dir_guard, "AppRpc_Hosted", app_plugin_source("AppRpc Hosted"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "AppRpc_Hosted", error));

    Model model;
    fill_model(model);
    TestBundle    loaded;
    PresetBundle& bundle = loaded.bundle;
    add_secrets(bundle);
    LiveSeams seams(&model, &bundle);

    const ScriptCompletion probe = run_probe(manager, "AppRpc_Hosted", "AppProbe");
    INFO(probe.error);
    INFO(probe.result.message);
    REQUIRE(probe.error.empty());
    const std::string& msg = probe.result.message;
    CHECK(field(msg, "type") == "AppModel");
    CHECK(field(msg, "objects") == "1");
    CHECK(field(msg, "name") == "Cube");
    CHECK(field(msg, "module") == "Kit/Parts");
    CHECK(field(msg, "facets") == "12");
    CHECK(field(msg, "instances") == "2");
    CHECK(field(msg, "printable1") == "False");
    CHECK(field(msg, "offset0") == "5,6,0");
    CHECK(field(msg, "size") == "10,20,30");
    CHECK(field(msg, "layer") == "0.12");
    CHECK(field(msg, "objsecret") == "None");
    CHECK(field(msg, "vname") == "Body");
    CHECK(field(msg, "vtype") == "ModelPart");
    CHECK(field(msg, "mesh") == "12");
    CHECK(field(msg, "meshvol") == "6000");
    CHECK(field(msg, "badobject").find("IndexError") == 0);
    CHECK(field(msg, "printer") == bundle.printers.get_edited_preset().name);
    CHECK(field(msg, "printers") == std::to_string(bundle.printers.get_presets().size()));
    CHECK(field(msg, "first") == "True");
    CHECK(field(msg, "byindex") == bundle.filaments.get_presets().front().name);
    CHECK(field(msg, "missing") == "None");
    CHECK(field(msg, "apikey") == "None");
    CHECK(field(msg, "password") == "None");
    CHECK(field(msg, "full") == bundle.full_config().opt_serialize("layer_height"));
    CHECK(std::stoi(field(msg, "fullkeys")) > 100);
    CHECK(field(msg, "slots") == std::to_string(bundle.filament_presets.size()));
    CHECK(field(msg, "bundle_id") == "''/False");
    CHECK(field(msg, "label") == bundle.printers.get_edited_preset().label(false));
    // Preset writes reach EdgeSlicer's checks (PluginPresetWriteApi); with no window they are refused.
    CHECK(field(msg, "write").find("PermissionError:") == 0);
    CHECK(field(msg, "write").find("no window") != std::string::npos);
    // The plater needs EdgeSlicer's window; the test process has none.
    CHECK(field(msg, "plater").find("no window") != std::string::npos);
    // EdgeSlicer's own refusal reaches the plugin as a RuntimeError with its text (no GUI here).
    CHECK(field(msg, "api").find("RuntimeError:") == 0);
    CHECK(field(msg, "api").find("not initialized") != std::string::npos);
    CHECK(field(msg, "gl") == "None");
    CHECK(field(msg, "selected") == "None");
    manager.unload_plugin("AppRpc_Hosted");
}
