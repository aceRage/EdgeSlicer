#include "PluginHostBindings.hpp"
#include "PluginHostUiMarshal.hpp"
#include "PluginHostSnapshot.hpp"
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/cast.h>
#include <pybind11/eval.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>

#include <libslic3r/Model.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/AppConfig.hpp>
#include "common_func/common_func.hpp"
#include <slic3r/plugin/OrcaApiVersion.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginJsonPy.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/GUI/GUI.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/OpenGLManager.hpp>
#include <slic3r/GUI/Plater.hpp>

#include <boost/algorithm/string/predicate.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <wx/app.h>
#include <wx/string.h>
#include <wx/thread.h>

namespace py = pybind11;

namespace Slic3r {
namespace {

Model*        g_live_model_for_testing  = nullptr;
PresetBundle* g_live_bundle_for_testing = nullptr;

GUI::Plater* current_plater()
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");

    GUI::Plater* plater = GUI::wxGetApp().plater();
    if (plater == nullptr)
        throw std::runtime_error("Plater is not available");

    return plater;
}

PresetBundle* current_preset_bundle()
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");

    PresetBundle* preset_bundle = GUI::wxGetApp().preset_bundle;
    if (preset_bundle == nullptr)
        throw std::runtime_error("Preset bundle is not available");

    return preset_bundle;
}

struct AppInfoSnapshot
{
    std::string version;
    std::string mode;
    std::string language;
    bool        stealth_mode = false;
};

AppInfoSnapshot snapshot_app_info()
{
    return plugin_host::run_on_ui_blocking([] {
        GUI::GUI_App&   app = GUI::wxGetApp();
        AppInfoSnapshot out;
        out.version  = Snapmaker_VERSION;
        out.mode     = app.is_editor() ? "editor" : "gcode viewer";
        out.language = GUI::into_u8(app.current_language_code_safe());
        out.stealth_mode = app.app_config != nullptr && app.app_config->get_stealth_mode();
        return out;
    });
}

struct GlInfoSnapshot
{
    bool        available = false;
    std::string vendor;
    std::string renderer;
    std::string version;
    std::string glsl_version;
    bool        core_profile = false;
};

GlInfoSnapshot snapshot_gl_info();

nlohmann::json gl_info_json(const GlInfoSnapshot& snap)
{
    if (!snap.available)
        return nlohmann::json::object();
    return nlohmann::json{{"vendor", snap.vendor},
                          {"renderer", snap.renderer},
                          {"version", snap.version},
                          {"glsl_version", snap.glsl_version},
                          {"core_profile", snap.core_profile}};
}

py::object gl_info()
{
    // In edge-plugin-host: EdgeSlicer's 3D view, asked over the host channel.
    const nlohmann::json info = plugin_ipc::in_child_process() ? plugin_ipc::call_host("host.gl_info") : gl_info_json(snapshot_gl_info());
    if (!info.is_object() || info.empty())
        return py::none();
    py::dict out;
    out["vendor"]       = info.value("vendor", std::string());
    out["renderer"]     = info.value("renderer", std::string());
    out["version"]      = info.value("version", std::string());
    out["glsl_version"] = info.value("glsl_version", std::string());
    out["core_profile"] = info.value("core_profile", false);
    return std::move(out);
}

py::dict app_info()
{
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    const AppInfoSnapshot snap = snapshot_app_info();
    py::dict              out;
    out["version"]  = snap.version;
    out["build"]    = std::string();
    out["mode"]     = snap.mode;
    out["language"] = snap.language;
    // App-config version is not exposed on Edge's GUI_App; leave empty rather than adding a
    // getter that would change the EDGE_PYTHON_PLUGINS=OFF binary.
    out["app_config_version"] = std::string();
    out["stealth_mode"]       = snap.stealth_mode;
    // Orca Cloud / Bambu account and the Bambu network plug-in are not part of this Edge build.
    out["is_signed_in"]           = false;
    out["is_bambu_signed_in"]     = false;
    out["network_plugin_version"] = std::string();
    out["network_plugin_error"]   = std::string();
    out["orca_api_version"]       = k_orca_api_version;
    return out;
}

py::object selected_printer()
{
    // Always None for now (below); the helper has no app to ask and needs no round trip for it.
    if (plugin_ipc::in_child_process())
        return py::none();
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    plugin_host::run_on_ui_blocking([] {
        (void) GUI::wxGetApp();
    });
    // Device identity (name, serial, address, access code) is withheld. A richer printer-connection
    // surface is Phase 10; this accessor exists so scripts can tell whether a machine is selected.
    return py::none();
}

std::unique_ptr<Model> snapshot_model()
{
    if (g_live_model_for_testing)
        return std::make_unique<Model>(*g_live_model_for_testing);
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    return plugin_host::run_on_ui_blocking([] {
        return std::make_unique<Model>(current_plater()->model());
    });
}

std::shared_ptr<PresetBundle> snapshot_preset_bundle()
{
    // Always copy. A fingerprint of selected names plus is_dirty misses a second edit while
    // already dirty, an edit-then-save with no read in between, project_config, and
    // preset add/rename/delete. Holding a full PresetBundle in a process-lifetime cache is
    // also the wrong shape for a read snapshot.
    if (g_live_bundle_for_testing)
        return std::make_shared<PresetBundle>(*g_live_bundle_for_testing);
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    return plugin_host::run_on_ui_blocking([] {
        return std::make_shared<PresetBundle>(*current_preset_bundle());
    });
}

// What a sandboxed plugin reads when EdgeSlicer itself runs without its window (tests, CLI).
constexpr const char* k_no_app_for_snapshot = "EdgeSlicer has no plater to read (it runs without its window)";

// The live model / preset bundle for a hosted plugin's snapshot (or the test seams). fn runs on the
// GUI thread and must copy everything it returns; it owns copies of what it captures (after a
// timeout the GUI thread may still run it).
template<typename Fn> nlohmann::json with_live_model(Fn fn)
{
    if (g_live_model_for_testing)
        return fn(*g_live_model_for_testing);
    if (wxTheApp == nullptr)
        throw std::runtime_error(k_no_app_for_snapshot);
    return plugin_host::run_on_ui_blocking([fn]() mutable { return fn(current_plater()->model()); });
}

template<typename Fn> nlohmann::json with_live_bundle(Fn fn)
{
    if (g_live_bundle_for_testing)
        return fn(*g_live_bundle_for_testing);
    if (wxTheApp == nullptr)
        throw std::runtime_error(k_no_app_for_snapshot);
    return plugin_host::run_on_ui_blocking([fn]() mutable { return fn(*current_preset_bundle()); });
}

GlInfoSnapshot snapshot_gl_info()
{
    // Do not call OpenGLManager::GLInfo getters off the UI thread, and do not call them at all
    // when there is no plater: they lazily detect() and would cache "N/A" for the session.
    if (wxTheApp == nullptr)
        return GlInfoSnapshot{};
    return plugin_host::run_on_ui_blocking([] {
        GlInfoSnapshot out;
        if (GUI::wxGetApp().plater() == nullptr)
            return out;
        const GUI::OpenGLManager::GLInfo& info = GUI::OpenGLManager::get_gl_info();
        if (info.get_version().empty() || info.get_version() == "N/A")
            return out;
        out.available    = true;
        out.vendor       = info.get_vendor();
        out.renderer     = info.get_renderer();
        out.version      = info.get_version();
        out.glsl_version = info.get_glsl_version();
        out.core_profile = info.is_core_profile();
        return out;
    });
}

// Token for orca.host.plater(): methods marshal to the UI thread and never store a live Plater*.
struct PlaterHandle
{};

// In edge-plugin-host: the plater's state, asked from EdgeSlicer (UI bridge).
nlohmann::json hosted_plater_state() { return plugin_ipc::call_host("host.plater.state"); }

// EdgeSlicer hands over an open file; its bytes go to the plugin's path with plain Python, so the rules for
// any file a plugin writes hold for this one (its own folder, the temp folder, a question for Downloads ...).
constexpr const char* k_save_project_copy = R"PY(
def save(handle, path):
    import builtins, os, shutil
    import _edge_files as host
    with builtins.open(host.adopt(handle, False, True), "rb") as copy:
        made = False
        try:
            with builtins.open(path, "wb") as out:
                made = True
                shutil.copyfileobj(copy, out, 1 << 20)
        except BaseException:
            if made:
                try:
                    os.remove(path)
                except OSError:
                    pass
            raise
    return os.path.abspath(path)
)PY";

// orca.host.plater().export_3mf_copy(path), as OrcaSlicer has it: writes the open project to path and
// returns None; the project keeps its name and its unsaved changes. ValueError for a path without .3mf,
// PermissionError when the plugin may not have the project or not write there, else RuntimeError.
void export_3mf_copy(const PlaterHandle&, const std::string& path)
{
    if (!boost::algorithm::iends_with(path, ".3mf"))
        throw py::value_error("export_3mf_copy() needs a path ending in .3mf");

    nlohmann::json value;
    std::string    error;
    if (plugin_ipc::in_child_process()) {
        try {
            // call_host's round trip releases the GIL while EdgeSlicer asks the user and writes.
            value = plugin_ipc::call_host(plugin_files::k_method_project, nlohmann::json::object());
        } catch (const std::runtime_error& e) {
            error = e.what();
        }
    } else {
        const std::string plugin_key = PluginAuditManager::instance().current_plugin();
        if (plugin_key.empty())
            throw std::runtime_error("export_3mf_copy must be called from a plugin callback");
        PluginDescriptor descriptor;
        if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor))
            throw std::runtime_error("plugin is not registered");
        plugin_files::FilesCall call;
        call.method          = plugin_files::k_method_project;
        call.plugin_key      = plugin_key;
        call.plugin_name     = descriptor.name;
        call.args            = nlohmann::json::object();
        call.may_block_on_ui = !plugin_import::ScopedSlicingStep::active();
        call.during_load     = PluginManager::instance().is_plugin_load_in_progress(plugin_key);
        call.helper_process  = reinterpret_cast<void*>(std::intptr_t(-1)); // this process (GetCurrentProcess())
        plugin_files::FilesOutcome outcome;
        {
            plugin_host::ScopedGilReleaseIfHeld nogil;
            outcome = plugin_files::run_files_call(call);
        }
        value = std::move(outcome.value);
        error = outcome.ok ? std::string() : outcome.error;
    }

    const std::string refused = plugin_files::k_refused_prefix;
    if (error.compare(0, refused.size(), refused) == 0) {
        PyErr_SetString(PyExc_PermissionError, ("EdgeSlicer: " + error.substr(refused.size())).c_str());
        throw py::error_already_set();
    }
    if (error.rfind("export_3mf_copy() ", 0) == 0)
        throw std::runtime_error(error);
    if (!error.empty() || !value.contains("handle"))
        throw std::runtime_error("Failed to write " + path + (error.empty() ? "" : ": " + error));

    py::dict scope;
    scope["__builtins__"] = py::module_::import("builtins");
    py::exec(k_save_project_copy, scope);
    std::string written;
    try {
        written = py::cast<std::string>(scope["save"](value["handle"].get<std::uint64_t>(), path));
    } catch (py::error_already_set& e) {
        if (e.matches(PyExc_OSError) && !e.matches(PyExc_PermissionError))
            throw std::runtime_error("Failed to write " + path + ": " + e.what());
        throw;
    }
    if (plugin_ipc::in_child_process()) {
        // EdgeSlicer removes a copy in the plugin's storage after this process has ended.
        try {
            plugin_ipc::call_host(plugin_files::k_method_copied, {{"path", written}});
        } catch (const std::exception&) {}
    }
}

// Raises the outcome of an import refusal as PermissionError, a bad call as ValueError.
[[noreturn]] void raise_import_error(const std::string& error)
{
    const std::string prefix = plugin_import::k_refused_prefix;
    if (error.compare(0, prefix.size(), prefix) == 0) {
        PyErr_SetString(PyExc_PermissionError, error.substr(prefix.size()).c_str());
        throw py::error_already_set();
    }
    if (error.rfind("bad import_files call:", 0) == 0)
        throw py::value_error(error);
    throw std::runtime_error(error);
}

// orca.host.plater().import_files(paths, title=None, source=None) (Edge extension,
// tests/design_plugin_downloads.md): files in the plugin's storage folder go onto the plate after
// EdgeSlicer's own checks and question. Returns {"imported": [...], "skipped": [...], "cancelled": bool}.
py::object import_files(const PlaterHandle&, const py::object& paths, const py::object& title, const py::object& source)
{
    if (py::isinstance<py::str>(paths) || py::isinstance<py::bytes>(paths) || !py::isinstance<py::iterable>(paths))
        throw py::type_error("import_files: paths must be a list of file paths");
    nlohmann::json args = {{"paths", nlohmann::json::array()}};
    const py::object fspath = py::module_::import("os").attr("fspath");
    for (const py::handle item : paths) {
        const py::object p = fspath(item);
        if (!py::isinstance<py::str>(p))
            throw py::type_error("import_files: every path must be a str or os.PathLike of str");
        args["paths"].push_back(p.cast<std::string>());
        if (args["paths"].size() > plugin_import::limits().max_files)
            break; // parse_import_args reports the cap
    }
    if (!title.is_none()) {
        if (!py::isinstance<py::str>(title))
            throw py::type_error("import_files: title must be a str");
        args["title"] = title.cast<std::string>();
    }
    if (!source.is_none()) {
        if (!py::isinstance<py::str>(source))
            throw py::type_error("import_files: source must be a str");
        args["source"] = source.cast<std::string>();
    }

    nlohmann::json value;
    if (plugin_ipc::in_child_process()) {
        try {
            // call_host's round trip releases the GIL while EdgeSlicer asks the user.
            value = plugin_ipc::call_host(plugin_import::k_method_import_files, args);
        } catch (const std::runtime_error& e) {
            raise_import_error(e.what());
        }
        return json_to_py(value);
    }

    const std::string plugin_key = PluginAuditManager::instance().current_plugin();
    if (plugin_key.empty())
        throw std::runtime_error("import_files must be called from a plugin callback");
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor))
        throw std::runtime_error("plugin is not registered");
    plugin_import::ImportCall call;
    call.plugin_key      = plugin_key;
    call.plugin_name     = descriptor.name;
    call.plugin_version  = descriptor.version;
    call.storage_dir     = boost::filesystem::path(PluginManager::instance().get_storage_dir(plugin_key));
    call.args            = std::move(args);
    call.may_block_on_ui = !plugin_import::ScopedSlicingStep::active();
    call.during_load     = PluginManager::instance().is_plugin_load_in_progress(plugin_key);
    plugin_import::ImportOutcome outcome;
    {
        plugin_host::ScopedGilReleaseIfHeld nogil;
        outcome = plugin_import::run_import(call);
    }
    if (!outcome.ok)
        raise_import_error(outcome.error);
    return json_to_py(outcome.value);
}

} // namespace

void host_bindings::set_live_model_for_testing(Model* model) { g_live_model_for_testing = model; }

namespace {
std::atomic<bool> g_plater_for_testing{false};
}
void host_bindings::set_plater_for_testing(bool on) { g_plater_for_testing = on; }
bool host_bindings::plater_set_for_testing() { return g_plater_for_testing.load(); }

void host_bindings::set_live_preset_bundle_for_testing(PresetBundle* bundle)
{
    g_live_bundle_for_testing = bundle;
}

nlohmann::json host_bindings::snapshot_model_json()
{
    nlohmann::json out = with_live_model([](Model& model) { return host_snapshot::model_json(model); });
    host_snapshot::check_size(out, "the model");
    return out;
}

nlohmann::json host_bindings::snapshot_model_mesh_json(const nlohmann::json& args)
{
    if (!args.is_object() || !args.contains("object_id") || !args.contains("volume_id") || !args["object_id"].is_number_unsigned() ||
        !args["volume_id"].is_number_unsigned())
        throw std::invalid_argument("bad host.model.mesh call: object_id and volume_id are needed");
    const std::uint64_t object_id = args["object_id"].get<std::uint64_t>();
    const std::uint64_t volume_id = args["volume_id"].get<std::uint64_t>();
    return with_live_model([object_id, volume_id](Model& model) { return host_snapshot::mesh_json(model, object_id, volume_id); });
}

nlohmann::json host_bindings::snapshot_preset_bundle_json()
{
    nlohmann::json out = with_live_bundle([](PresetBundle& bundle) { return host_snapshot::bundle_json(bundle); });
    host_snapshot::check_size(out, "the preset bundle");
    return out;
}

nlohmann::json host_bindings::snapshot_preset_json(const nlohmann::json& args)
{
    return with_live_bundle([args](PresetBundle& bundle) { return host_snapshot::bundle_preset_json(bundle, args); });
}

nlohmann::json host_bindings::snapshot_gl_info_json() { return gl_info_json(snapshot_gl_info()); }

nlohmann::json host_bindings::snapshot_app_info_json()
{
    const AppInfoSnapshot snap = snapshot_app_info();
    nlohmann::json        out;
    out["version"]                = snap.version;
    out["build"]                  = std::string();
    out["mode"]                   = snap.mode;
    out["language"]               = snap.language;
    out["app_config_version"]     = std::string();
    out["stealth_mode"]           = snap.stealth_mode;
    out["is_signed_in"]           = false;
    out["is_bambu_signed_in"]     = false;
    out["network_plugin_version"] = std::string();
    out["network_plugin_error"]   = std::string();
    out["orca_api_version"]       = k_orca_api_version;
    return out;
}

void host_bindings::register_app(py::module_& host)
{
    py::class_<PlaterHandle>(host, "Plater")
        .def("model", [](const PlaterHandle&) -> py::object {
            if (plugin_ipc::in_child_process())
                return host_bindings::hosted_model();
            return py::cast(snapshot_model());
        })
        .def("is_project_dirty", [](const PlaterHandle&) {
            if (plugin_ipc::in_child_process())
                return hosted_plater_state().value("project_dirty", false);
            return plugin_host::run_on_ui_blocking([] { return current_plater()->is_project_dirty(); });
        })
        .def("is_presets_dirty", [](const PlaterHandle&) {
            if (plugin_ipc::in_child_process())
                return hosted_plater_state().value("presets_dirty", false);
            return plugin_host::run_on_ui_blocking([] { return current_plater()->is_presets_dirty(); });
        })
        .def("inside_snapshot_capture", [](const PlaterHandle&) {
            if (plugin_ipc::in_child_process())
                return hosted_plater_state().value("inside_snapshot_capture", false);
            return plugin_host::run_on_ui_blocking([] { return current_plater()->inside_snapshot_capture(); });
        })
        .def("project_path", [](const PlaterHandle&) {
            // In the helper: empty unless the plugin's grants cover the project's folder.
            if (plugin_ipc::in_child_process())
                return hosted_plater_state().value("project_path", std::string());
            return plugin_host::run_on_ui_blocking([] {
                return GUI::into_u8(current_plater()->get_project_filename(".3mf"));
            });
        })
        .def("export_3mf_copy", &export_3mf_copy, py::arg("path"),
             "Write a copy of the open project to path (a .3mf file). The project keeps its name and its unsaved changes. "
             "EdgeSlicer asks the user first, and leaves printer logins, addresses, serial numbers, account ids, local folders, "
             "print history and attached files out of the copy.")
        .def("import_files", &import_files, py::arg("paths"), py::arg("title") = py::none(), py::arg("source") = py::none(),
             "Edge extension: add files from the plugin's storage folder (see orca.host.plugin.downloads_dir()) to the plate. "
             "EdgeSlicer checks them, copies them out and asks the user first. Returns a dict with \"imported\" (names), "
             "\"skipped\" ([{name, reason}]) and \"cancelled\". Raises PermissionError when imports are refused here. "
             "Feature test: hasattr(orca.host.Plater, \"import_files\").");

    host.def("plater", [] {
        if (plugin_ipc::in_child_process()) {
            (void) hosted_plater_state(); // raises when EdgeSlicer has no plater
            return PlaterHandle{};
        }
        if (host_bindings::plater_set_for_testing())
            return PlaterHandle{}; // tests: the handle's calls use their own seams
        if (wxTheApp == nullptr)
            throw std::runtime_error("OrcaSlicer application is not initialized");
        plugin_host::run_on_ui_blocking([] { (void) current_plater(); });
        return PlaterHandle{};
    });
    // In edge-plugin-host: HostedModel / HostedPresetBundle snapshots read from EdgeSlicer.
    host.def("model", []() -> py::object {
        if (plugin_ipc::in_child_process())
            return host_bindings::hosted_model();
        return py::cast(snapshot_model());
    });
    host.def("preset_bundle", []() -> py::object {
        if (plugin_ipc::in_child_process())
            return host_bindings::hosted_preset_bundle();
        return py::cast(snapshot_preset_bundle());
    });
    host.def("app_info", []() -> py::dict {
        if (plugin_ipc::in_child_process()) {
            const nlohmann::json info = plugin_ipc::call_host("host.app_info");
            py::dict             out;
            for (auto it = info.begin(); it != info.end(); ++it) {
                if (it.value().is_boolean())
                    out[it.key().c_str()] = it.value().get<bool>();
                else if (it.value().is_string())
                    out[it.key().c_str()] = it.value().get<std::string>();
                else if (it.value().is_number_integer())
                    out[it.key().c_str()] = it.value().get<long long>();
                else if (it.value().is_number())
                    out[it.key().c_str()] = it.value().get<double>();
                else
                    out[it.key().c_str()] = it.value().dump();
            }
            return out;
        }
        return app_info();
    },
             "The running app: version, build, mode, language, stealth_mode, orca_api_version. "
             "Cloud sign-in and network-plugin fields are empty on Edge.");
    host.def("gl_info", &gl_info,
             "OpenGL vendor, renderer, version, glsl_version and core_profile of the 3D view; None before it has been created.");
    host.def("selected_printer", &selected_printer,
             "Printer selected in the device list. Always None in this Edge build (Phase 10).");
}

} // namespace Slic3r
