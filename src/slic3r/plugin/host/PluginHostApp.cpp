#include "PluginHostBindings.hpp"
#include "PluginHostUiMarshal.hpp"
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/cast.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>

#include <libslic3r/Model.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/AppConfig.hpp>
#include "common_func/common_func.hpp"
#include <slic3r/plugin/OrcaApiVersion.hpp>
#include <slic3r/GUI/GUI.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/OpenGLManager.hpp>
#include <slic3r/GUI/Plater.hpp>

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

py::object gl_info()
{
    // Do not call OpenGLManager::GLInfo getters off the UI thread, and do not call them at all
    // when there is no plater: they lazily detect() and would cache "N/A" for the session.
    if (wxTheApp == nullptr)
        return py::none();
    const GlInfoSnapshot snap = plugin_host::run_on_ui_blocking([] {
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
    if (!snap.available)
        return py::none();
    py::dict out;
    out["vendor"]       = snap.vendor;
    out["renderer"]     = snap.renderer;
    out["version"]      = snap.version;
    out["glsl_version"] = snap.glsl_version;
    out["core_profile"] = snap.core_profile;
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

// Token for orca.host.plater(): methods marshal to the UI thread and never store a live Plater*.
struct PlaterHandle
{};

// In edge-plugin-host: the plater's state, asked from EdgeSlicer (UI bridge).
nlohmann::json hosted_plater_state() { return plugin_ipc::call_host("host.plater.state"); }

void export_3mf_copy(PlaterHandle&, const std::string&)
{
    throw edge_plugin_api_unavailable("orca.host.Plater.export_3mf_copy");
}

} // namespace

void host_bindings::set_live_model_for_testing(Model* model) { g_live_model_for_testing = model; }

void host_bindings::set_live_preset_bundle_for_testing(PresetBundle* bundle)
{
    g_live_bundle_for_testing = bundle;
}

nlohmann::json host_bindings::snapshot_model_json()
{
    std::unique_ptr<Model> model = snapshot_model();
    nlohmann::json         out;
    out["objects"] = nlohmann::json::array();
    if (!model)
        return out;
    for (ModelObject* object : model->objects) {
        if (object == nullptr)
            continue;
        nlohmann::json obj;
        obj["name"] = object->name;
        const BoundingBoxf3 bb = object->bounding_box_exact();
        obj["bbox_min"]        = nlohmann::json::array({bb.min.x(), bb.min.y(), bb.min.z()});
        obj["bbox_max"]        = nlohmann::json::array({bb.max.x(), bb.max.y(), bb.max.z()});
        // UI bridge: the parts (name, size in object coordinates) and the copies (offset,
        // printable), so a hosted plugin counts and names them as in-process. Meshes stay here.
        obj["volumes"] = nlohmann::json::array();
        for (const ModelVolume* volume : object->volumes) {
            if (volume == nullptr || obj["volumes"].size() >= 1024)
                continue;
            const BoundingBoxf3 vb = volume->mesh().bounding_box();
            obj["volumes"].push_back({{"name", volume->name},
                                      {"min", nlohmann::json::array({vb.min.x(), vb.min.y(), vb.min.z()})},
                                      {"max", nlohmann::json::array({vb.max.x(), vb.max.y(), vb.max.z()})}});
        }
        obj["instances"] = nlohmann::json::array();
        for (const ModelInstance* instance : object->instances) {
            if (instance == nullptr || obj["instances"].size() >= 1024)
                continue;
            const Vec3d o = instance->get_offset();
            obj["instances"].push_back({{"offset", nlohmann::json::array({o.x(), o.y(), o.z()})}, {"printable", instance->printable}});
        }
        out["objects"].push_back(std::move(obj));
    }
    if (!model->objects.empty()) {
        const BoundingBoxf3 model_bb = model->bounding_box_approx();
        out["bbox_min"]              = nlohmann::json::array({model_bb.min.x(), model_bb.min.y(), model_bb.min.z()});
        out["bbox_max"]              = nlohmann::json::array({model_bb.max.x(), model_bb.max.y(), model_bb.max.z()});
    }
    return out;
}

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
        .def("model", [](const PlaterHandle&) -> std::unique_ptr<Model> {
            if (plugin_ipc::in_child_process())
                return plugin_ipc::model_from_snapshot_json(plugin_ipc::call_host("host.model"));
            return snapshot_model();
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
             "Not available in this Edge build (needs the 3D view thumbnail path).");

    host.def("plater", [] {
        if (plugin_ipc::in_child_process()) {
            (void) hosted_plater_state(); // raises when EdgeSlicer has no plater
            return PlaterHandle{};
        }
        if (wxTheApp == nullptr)
            throw std::runtime_error("OrcaSlicer application is not initialized");
        plugin_host::run_on_ui_blocking([] { (void) current_plater(); });
        return PlaterHandle{};
    });
    host.def("model", []() -> std::unique_ptr<Model> {
        if (plugin_ipc::in_child_process())
            return plugin_ipc::model_from_snapshot_json(plugin_ipc::call_host("host.model"));
        return snapshot_model();
    });
    host.def("preset_bundle", &snapshot_preset_bundle);
    host.def("app_info", []() -> py::dict {
        if (plugin_ipc::in_child_process()) {
            const nlohmann::json info = plugin_ipc::call_host("host.app_info");
            py::dict             out;
            for (auto it = info.begin(); it != info.end(); ++it) {
                if (it.value().is_boolean())
                    out[it.key().c_str()] = it.value().get<bool>();
                else if (it.value().is_string())
                    out[it.key().c_str()] = it.value().get<std::string>();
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
