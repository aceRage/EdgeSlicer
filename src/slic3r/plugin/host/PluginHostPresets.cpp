#include "PluginHostBindings.hpp"
#include "slic3r/plugin/PluginBindingUtils.hpp"
#include "slic3r/plugin/OrcaApiVersion.hpp"

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/cast.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>
#include <pybind11/stl.h>

#include <libslic3r/Preset.hpp>
#include <libslic3r/PresetBundle.hpp>

#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPresetWriteApi.hpp>
#include <slic3r/plugin/host/PluginHostUiMarshal.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include <nlohmann/json.hpp>

#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;

namespace Slic3r {
namespace {

py::list current_filament_presets(const PresetBundle& bundle)
{
    py::list presets;
    for (const std::string& preset_name : bundle.filament_presets) {
        const Preset* preset = bundle.filaments.find_preset(preset_name);
        if (preset == nullptr)
            presets.append(py::none());
        else
            presets.append(Preset(*preset));
    }
    return presets;
}

PresetCollection& printer_presets(PresetBundle& bundle)
{
    return static_cast<PresetCollection&>(bundle.printers);
}

struct PresetEditor
{
    Preset::Type type = Preset::TYPE_INVALID;
};

const char* preset_tab_name(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT:    return "process";
    case Preset::TYPE_FILAMENT: return "filament";
    case Preset::TYPE_PRINTER:  return "printer";
    default:                    return "preset";
    }
}

[[noreturn]] void preset_write_unavailable(const char* name)
{
    throw edge_plugin_api_unavailable(std::string("orca.host.preset.") + name);
}

// ---- preset writes (plugin/PluginPresetWriteApi.hpp) ------------------------------------------------
//
// Orca's staged update lifecycle: begin_update() binds one target in EdgeSlicer (selecting it through
// the normal flow when another preset is named), set() stages serialized values HERE, commit() sends
// the whole batch, which EdgeSlicer checks again in full (target, slot, keys, values, consent) and
// applies to the edited preset, or not at all. The transaction holds names, never pointers.

[[noreturn]] void raise_preset_error(const std::string& error)
{
    const std::string refused = plugin_preset::k_refused_prefix;
    const std::string invalid = plugin_preset::k_invalid_prefix;
    if (error.compare(0, refused.size(), refused) == 0) {
        PyErr_SetString(PyExc_PermissionError, error.substr(refused.size()).c_str());
        throw py::error_already_set();
    }
    if (error.compare(0, invalid.size(), invalid) == 0)
        throw py::value_error(error.substr(invalid.size()));
    throw std::runtime_error(error);
}

// One host call: over the channel from the helper, directly for an in-process plugin.
nlohmann::json preset_call(const char* method, const nlohmann::json& args)
{
    if (plugin_ipc::in_child_process()) {
        try {
            // call_host's round trip releases the GIL while EdgeSlicer asks the user.
            return plugin_ipc::call_host(method, args);
        } catch (const std::runtime_error& e) {
            raise_preset_error(e.what());
        }
    }
    const std::string plugin_key = PluginAuditManager::instance().current_plugin();
    if (plugin_key.empty())
        throw std::runtime_error("orca.host.preset must be called from a plugin callback");
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor))
        throw std::runtime_error("plugin is not registered");
    plugin_preset::PresetCall call;
    call.method          = method;
    call.plugin_key      = plugin_key;
    call.plugin_name     = descriptor.name;
    call.plugin_version  = descriptor.version;
    call.args            = args;
    call.may_block_on_ui = !plugin_import::ScopedSlicingStep::active();
    call.during_load     = PluginManager::instance().is_plugin_load_in_progress(plugin_key);
    plugin_preset::PresetOutcome outcome;
    {
        plugin_host::ScopedGilReleaseIfHeld nogil;
        outcome = plugin_preset::run_preset_call(call);
    }
    if (!outcome.ok)
        raise_preset_error(outcome.error);
    return outcome.value;
}

// A value as the serialized text EdgeSlicer parses: str as is, bool as 1/0, numbers via str().
std::string serialized_value(const py::object& value)
{
    if (py::isinstance<py::str>(value))
        return value.cast<std::string>();
    if (py::isinstance<py::bool_>(value))
        return value.cast<bool>() ? "1" : "0";
    if (py::isinstance<py::int_>(value) || py::isinstance<py::float_>(value))
        return py::str(value).cast<std::string>();
    throw py::type_error("a preset value must be its serialized string form (str, or a bool / int / float)");
}

struct PresetUpdateResult
{
    Preset::Type             type                    = Preset::TYPE_INVALID;
    std::string              target_name;
    bool                     selection_changed       = false;
    int                      slot_number             = -1; // 1-based for filament, -1 otherwise
    bool                     slot_assignment_changed = false;
    std::vector<int>         shared_slots;
    std::vector<std::string> keys;
    bool                     dirty                   = false;
};

struct PresetTransaction
{
    Preset::Type type                    = Preset::TYPE_INVALID;
    std::string  target_name;
    bool         filament                = false;
    int          slot_number             = 0; // 1-based, filament slot form only
    std::string  slot_snapshot;
    bool         selection_changed       = false;
    bool         slot_assignment_changed = false;

    std::vector<std::pair<std::string, std::string>> staged;
    std::set<std::string>                            staged_keys;
    bool                                             committed = false;

    void set(const std::string& key, const py::object& value)
    {
        if (committed)
            throw std::runtime_error("This preset transaction has already been committed; start a new begin_update()");
        if (key.empty())
            throw std::invalid_argument("A setting key is required");
        if (!staged_keys.insert(key).second)
            throw std::invalid_argument("Setting \"" + key + "\" is already staged in this transaction; "
                                        "conflicting duplicate writes to one setting are rejected");
        staged.emplace_back(key, serialized_value(value));
    }

    PresetUpdateResult commit()
    {
        if (committed)
            throw std::runtime_error("This preset transaction has already been committed; start a new begin_update()");
        if (staged.empty())
            throw std::invalid_argument("Nothing is staged in this transaction; call set() first");
        nlohmann::json values = nlohmann::json::array();
        for (const auto& [k, v] : staged)
            values.push_back(nlohmann::json::array({k, v}));
        nlohmann::json args = {{"category", preset_tab_name(type)}, {"target_name", target_name}, {"values", std::move(values)}};
        if (filament && slot_number > 0) {
            args["slot_number"]   = slot_number;
            args["slot_snapshot"] = slot_snapshot;
        }
        const nlohmann::json v = preset_call(plugin_preset::k_method_commit, args);
        committed              = true;
        PresetUpdateResult r;
        r.type                    = type;
        r.target_name             = v.value("target_name", target_name);
        r.selection_changed       = selection_changed;
        r.slot_number             = filament && slot_number > 0 ? slot_number : -1;
        r.slot_assignment_changed = slot_assignment_changed;
        r.keys                    = v.value("keys", std::vector<std::string>());
        r.dirty                   = v.value("dirty", false);
        r.shared_slots            = v.value("shared_slots", std::vector<int>());
        return r;
    }
};

PresetTransaction begin_update(Preset::Type type, int slot_number, const std::string& preset_name)
{
    nlohmann::json args = {{"category", preset_tab_name(type)}, {"preset_name", preset_name}};
    if (slot_number > 0)
        args["slot_number"] = slot_number;
    const nlohmann::json v = preset_call(plugin_preset::k_method_begin, args);
    PresetTransaction    t;
    t.type                    = type;
    t.target_name             = v.value("target_name", std::string());
    t.filament                = type == Preset::TYPE_FILAMENT;
    t.slot_number             = slot_number;
    t.slot_snapshot           = v.value("slot_snapshot", std::string());
    t.selection_changed       = v.value("selection_changed", false);
    t.slot_assignment_changed = v.value("slot_assignment_changed", false);
    if (t.target_name.empty())
        throw std::runtime_error("EdgeSlicer did not name the bound preset");
    return t;
}

} // namespace

void host_bindings::register_presets(py::module_& host)
{
    auto preset  = host.def_submodule("preset", "Preset operations: begin_update/set/commit change the edited preset "
                                                "after EdgeSlicer asks the user; nothing is saved");
    auto bundles = preset.def_submodule("bundles", "Local preset bundle operations");
    bundles.def(
        "reload_local",
        [](const std::string&) { preset_write_unavailable("bundles.reload_local"); },
        py::arg("bundle_id"),
        "Reload one local preset bundle. Not available in this Edge build.");
    bundles.def(
        "list_ids",
        []() -> std::vector<std::string> { preset_write_unavailable("bundles.list_ids"); },
        "IDs of local preset bundles. Not available in this Edge build.");

    py::enum_<Preset::Type>(host, "PresetType")
        .value("Invalid", Preset::TYPE_INVALID)
        .value("Print", Preset::TYPE_PRINT)
        .value("SlaPrint", Preset::TYPE_SLA_PRINT)
        .value("Filament", Preset::TYPE_FILAMENT)
        .value("SlaMaterial", Preset::TYPE_SLA_MATERIAL)
        .value("Printer", Preset::TYPE_PRINTER)
        .value("PhysicalPrinter", Preset::TYPE_PHYSICAL_PRINTER)
        .value("Plate", Preset::TYPE_PLATE)
        .value("Model", Preset::TYPE_MODEL);

    py::class_<PresetUpdateResult>(preset, "PresetUpdateResult",
                                   "Outcome of one committed preset transaction: target_name is the edited preset, "
                                   "selection_changed whether begin_update() selected it, slot_number the 1-based filament "
                                   "slot (-1 otherwise), slot_assignment_changed whether the slot got another preset, "
                                   "shared_slots every slot assigned the edited (shared) preset, keys the settings applied "
                                   "and dirty whether the edited preset now differs from its saved state.")
        .def_readonly("type", &PresetUpdateResult::type)
        .def_readonly("target_name", &PresetUpdateResult::target_name)
        .def_readonly("selection_changed", &PresetUpdateResult::selection_changed)
        .def_readonly("slot_number", &PresetUpdateResult::slot_number)
        .def_readonly("slot_assignment_changed", &PresetUpdateResult::slot_assignment_changed)
        .def_readonly("shared_slots", &PresetUpdateResult::shared_slots)
        .def_readonly("keys", &PresetUpdateResult::keys)
        .def_readonly("dirty", &PresetUpdateResult::dirty)
        .def_property_readonly("category", [](const PresetUpdateResult& r) { return preset_tab_name(r.type); })
        .def("__repr__", [](const PresetUpdateResult& r) {
            return std::string("<PresetUpdateResult ") + preset_tab_name(r.type) + " \"" + r.target_name + "\" keys=" +
                   std::to_string(r.keys.size()) + ">";
        });

    py::class_<PresetTransaction>(preset, "PresetTransaction",
                                  "A staged edit of one preset, returned by begin_update(). set() stages a serialized value; "
                                  "commit() sends the batch to EdgeSlicer, which checks every key and value and applies all of "
                                  "them to the edited preset, or none. Nothing is saved: the preset shows as modified until the "
                                  "user saves it.")
        .def_readonly("type", &PresetTransaction::type)
        .def_readonly("target_name", &PresetTransaction::target_name)
        .def_readonly("selection_changed", &PresetTransaction::selection_changed)
        .def_property_readonly("slot_number", [](const PresetTransaction& t) { return t.filament && t.slot_number > 0 ? t.slot_number : -1; })
        .def_property_readonly("category", [](const PresetTransaction& t) { return preset_tab_name(t.type); })
        .def_property_readonly("staged_keys", [](const PresetTransaction& t) {
            std::vector<std::string> keys;
            for (const auto& entry : t.staged)
                keys.push_back(entry.first);
            return keys;
        })
        .def("set", &PresetTransaction::set, py::arg("key"), py::arg("value"),
             "Stage one setting (its serialized string form). Staging the same key twice raises ValueError.")
        .def("commit", &PresetTransaction::commit,
             "Apply every staged setting to the edited preset through EdgeSlicer's checks. A bad key or value raises "
             "ValueError and applies nothing; a refused change (secret or protected key, no consent) raises PermissionError; "
             "a target that changed since begin_update() raises RuntimeError.");

    py::class_<PresetEditor>(preset, "PresetEditor",
                             "Handle to one category of edited preset (process, printer, filament). EdgeSlicer asks the "
                             "user before a plugin changes presets, never writes secrets or post-processing scripts, and "
                             "saves nothing: changes show as modified until the user saves them.")
        .def_readonly("type", &PresetEditor::type)
        .def(
            "begin_update",
            [](const PresetEditor& editor, const std::string& preset_name) {
                if (editor.type == Preset::TYPE_FILAMENT && !preset_name.empty())
                    throw std::invalid_argument("begin_update on the filament editor takes (slot_number, preset_name=\"\"); use "
                                                "orca.host.preset.filament.begin_update(slot_number, ...)");
                return begin_update(editor.type, 0, preset_name);
            },
            py::arg("preset_name") = "",
            "Bind this category's edited preset (or select preset_name through the normal flow first) and return a "
            "PresetTransaction.")
        .def(
            "begin_update",
            [](const PresetEditor& editor, int slot_number, const std::string& preset_name) {
                if (editor.type != Preset::TYPE_FILAMENT)
                    throw std::invalid_argument("The slot_number form of begin_update() is only available on "
                                                "orca.host.preset.filament");
                if (slot_number < 1)
                    throw std::invalid_argument("Filament slot numbers are 1-based");
                return begin_update(editor.type, slot_number, preset_name);
            },
            py::arg("slot_number"), py::arg("preset_name") = "",
            "Bind the filament preset of a 1-based slot; a preset_name selects that preset for the slot first (the "
            "sidebar's normal path). Returns a PresetTransaction.")
        .def(
            "update",
            [](const PresetEditor& editor, const std::string& key, const py::object& value) {
                PresetTransaction t = begin_update(editor.type, 0, std::string());
                t.set(key, value);
                return t.commit();
            },
            py::arg("key"), py::arg("value"),
            "Set one setting of the edited preset: begin_update(), set(key, value), commit().")
        .def(
            "update",
            [](const PresetEditor& editor, int slot_number, const std::string& key, const py::object& value) {
                if (editor.type != Preset::TYPE_FILAMENT)
                    throw std::invalid_argument("The slot_number form of update() is only available on "
                                                "orca.host.preset.filament");
                if (slot_number < 1)
                    throw std::invalid_argument("Filament slot numbers are 1-based");
                PresetTransaction t = begin_update(editor.type, slot_number, std::string());
                t.set(key, value);
                return t.commit();
            },
            py::arg("slot_number"), py::arg("key"), py::arg("value"),
            "Set one setting of the filament preset of a 1-based slot.");

    preset.attr("process")  = py::cast(PresetEditor{Preset::TYPE_PRINT});
    preset.attr("printer")  = py::cast(PresetEditor{Preset::TYPE_PRINTER});
    preset.attr("filament") = py::cast(PresetEditor{Preset::TYPE_FILAMENT});

    py::class_<Preset>(host, "Preset")
        .def_readonly("type", &Preset::type)
        .def_readonly("name", &Preset::name)
        .def_readonly("alias", &Preset::alias)
        .def_readonly("file", &Preset::file)
        .def_readonly("is_default", &Preset::is_default)
        .def_readonly("is_external", &Preset::is_external)
        .def_readonly("is_system", &Preset::is_system)
        .def_readonly("is_visible", &Preset::is_visible)
        .def_readonly("is_dirty", &Preset::is_dirty)
        .def_readonly("is_compatible", &Preset::is_compatible)
        .def_readonly("is_project_embedded", &Preset::is_project_embedded)
        // Orca 2.5 preset bundles are not part of this Edge build: no preset comes from one.
        .def_property_readonly("bundle_id", [](const Preset&) { return std::string(); })
        .def("is_from_bundle", [](const Preset&) { return false; })
        .def("is_user", &Preset::is_user)
        .def("label", &Preset::label, py::arg("no_alias") = false)
        .def("config_keys", [](const Preset& p) { return p.config.keys(); })
        .def("config_value", [](const Preset& p, const std::string& key) {
            return config_value_or_none(p.config, key);
        });

    py::class_<PresetCollection, std::unique_ptr<PresetCollection, py::nodelete>>(host, "PresetCollection")
        .def("size", &PresetCollection::size)
        .def("get_selected_preset", [](const PresetCollection& collection) -> Preset { return collection.get_selected_preset(); })
        .def("selected_preset", [](const PresetCollection& collection) -> Preset { return collection.get_selected_preset(); })
        .def("get_selected_preset_name", &PresetCollection::get_selected_preset_name)
        .def("selected_preset_name", &PresetCollection::get_selected_preset_name)
        .def("get_edited_preset", [](const PresetCollection& collection) -> Preset { return collection.get_edited_preset(); })
        .def("edited_preset", [](const PresetCollection& collection) -> Preset { return collection.get_edited_preset(); })
        .def("preset", [](PresetCollection& collection, size_t index) -> Preset {
            if (index >= collection.size())
                throw py::index_error("preset index out of range");
            return collection.preset(index);
        })
        .def("find_preset", [](PresetCollection& collection, const std::string& name) -> py::object {
            Preset* preset = collection.find_preset(name);
            if (preset == nullptr)
                return py::none();
            return py::cast(Preset(*preset));
        })
        .def("preset_names", [](const PresetCollection& collection) {
            std::vector<std::string> names;
            names.reserve(collection.get_presets().size());
            for (const Preset& p : collection.get_presets())
                names.push_back(p.name);
            return names;
        });

    py::class_<PresetBundle, std::shared_ptr<PresetBundle>>(host, "PresetBundle")
        .def_property_readonly("prints", [](PresetBundle& bundle) -> PresetCollection& {
            return bundle.prints;
        }, py::return_value_policy::reference_internal)
        .def_property_readonly("printers", &printer_presets, py::return_value_policy::reference_internal)
        .def_property_readonly("filaments", [](PresetBundle& bundle) -> PresetCollection& {
            return bundle.filaments;
        }, py::return_value_policy::reference_internal)
        .def_property_readonly("sla_prints", [](PresetBundle& bundle) -> PresetCollection& {
            return bundle.sla_prints;
        }, py::return_value_policy::reference_internal)
        .def_property_readonly("sla_materials", [](PresetBundle& bundle) -> PresetCollection& {
            return bundle.sla_materials;
        }, py::return_value_policy::reference_internal)
        .def("current_process_preset", [](const PresetBundle& bundle) -> Preset { return bundle.prints.get_edited_preset(); })
        .def("current_print_preset", [](const PresetBundle& bundle) -> Preset { return bundle.prints.get_edited_preset(); })
        .def("current_printer_preset", [](const PresetBundle& bundle) -> Preset { return bundle.printers.get_edited_preset(); })
        .def("current_filament_preset_names", [](PresetBundle& bundle) {
            return bundle.filament_presets;
        })
        .def("current_filament_presets", &current_filament_presets)
        .def("full_config_keys", [](const PresetBundle& bundle) {
            return bundle.full_config().keys();
        })
        .def("full_config_value", [](const PresetBundle& bundle, const std::string& key) {
            return config_value_or_none(bundle.full_config(), key);
        });

    (void) preset_tab_name;
}

} // namespace Slic3r
