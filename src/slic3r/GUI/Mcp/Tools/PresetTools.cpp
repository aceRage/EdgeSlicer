// Presets and their settings.
// Edge, the MCP port (OrcaSlicer #17819): preset_list, preset_select, settings_get and settings_set,
// under upstream's names. Upstream's versions sit on its Operations layer (PresetOps); these do what the instance
// API's handlers do on the GUI thread (RemoteAccess::api_select_preset, api_process_set): the tab's own select and
// load, then Plater::on_config_change.
//
// What they can change: the selection of the three presets, and the edited copy of the selected printer, process or
// filament preset. Nothing is saved as a preset. They have no route to the app's configuration (Preferences), the
// command line or the endpoint, and McpSettingRules.hpp lists the preset keys settings_set refuses.
//
// Edge, settings reach (2026-12-12): settings_get / settings_set also reach an object's, a part's and a height range's
// own settings (upstream's `target`), as the object list's settings rows do.
//
// Edge, vendor seed (mcp/gaps-01): vendor_list and preset_add_system enable system printer models in the
// scratch datadir (AppConfig models / variants) so preset_list / preset_select can reach BBL, Elegoo, etc.
// Without a restart. Default materials of newly enabled models are marked installed.
//
// Not ported: preset_save / rename / delete, the filament slot commands, the Preferences commands
// (preferences_get / preferences_set), plate settings.

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AsciiCtype.hpp"
#include "slic3r/GUI/Mcp/McpFileRules.hpp"
#include "slic3r/GUI/Mcp/McpReach.hpp"
#include "slic3r/GUI/Mcp/McpSettingRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Tab.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/PresetUpdater.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <set>
#include <exception>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

Preset::Type preset_type(const std::string& type)
{
    if (type == "printer")
        return Preset::TYPE_PRINTER;
    if (type == "process")
        return Preset::TYPE_PRINT;
    if (type == "filament")
        return Preset::TYPE_FILAMENT;
    fail("invalid_argument", "type is printer, process or filament");
}

PresetBundle& ui_bundle()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        fail("not_ready", "The presets are not loaded yet");
    return *bundle;
}

PresetCollection& preset_collection(PresetBundle& bundle, Preset::Type type)
{
    if (type == Preset::TYPE_PRINTER)
        return bundle.printers;
    if (type == Preset::TYPE_PRINT)
        return bundle.prints;
    return bundle.filaments;
}

Tab& preset_tab(Preset::Type type)
{
    Tab* tab = wxGetApp().get_tab(type);
    if (tab == nullptr)
        fail("not_ready", "The settings tab is not up yet");
    return *tab;
}

// The unsaved edits of a collection's selected preset, to put on the preset selected next (what the app's
// "Transfer" does).
DynamicPrintConfig unsaved_edits(PresetCollection& presets)
{
    DynamicPrintConfig edits;
    if (!presets.current_is_dirty())
        return edits;
    const Preset& edited = presets.get_edited_preset();
    for (const std::string& key : presets.current_dirty_options())
        if (const ConfigOption* option = edited.config.option(key))
            edits.set_key_value(key, option->clone());
    return edits;
}

json dirty_json(PresetBundle& bundle)
{
    return {{"printer", bundle.printers.current_is_dirty()}, {"process", bundle.prints.current_is_dirty()}, {"filament", bundle.filaments.current_is_dirty()}};
}

json selection_json(PresetBundle& bundle)
{
    json filaments = json::array();
    for (const std::string& name : bundle.filament_presets)
        filaments.push_back(name);
    return {{"printer", bundle.printers.get_selected_preset_name()},
            {"process", bundle.prints.get_selected_preset_name()},
            {"filaments", std::move(filaments)},
            {"dirty", dirty_json(bundle)}};
}

// A JSON value as the text a config file would hold for the setting.
std::string setting_text(const std::string& key, const json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_boolean())
        return value.get<bool>() ? "1" : "0";
    if (value.is_number())
        return value.dump();
    if (value.is_array()) {
        std::string out;
        for (const json& item : value) {
            if (item.is_array() || item.is_object() || item.is_null())
                fail("invalid_value", key + ": a list holds texts, numbers or booleans");
            out += (out.empty() ? "" : ",") + setting_text(key, item);
        }
        return out;
    }
    fail("invalid_value", key + ": give the value as text, a number, a boolean or a list of those");
}

std::size_t list_size(const ConfigOption* option)
{
    const auto* list = dynamic_cast<const ConfigOptionVectorBase*>(option);
    return list != nullptr ? list->size() : 0;
}

// Edge (mcp gaps 21): one value for a setting with one per extruder or flow type would take the place of all of them.
// The setting's field writes the one on view and leaves the others, so the caller has to say what each becomes. In
// agent test mode only: elsewhere settings_set takes the shorter list as before.
void refuse_shorter_list(const std::string& key, const ConfigOption* held, const ConfigOption* given)
{
    if (!AgentTestMode::enabled() || held == nullptr || !is_per_slot_setting(key))
        return;
    if (const std::string why = short_list_refusal(key, list_size(held), list_size(given), held->serialize()); !why.empty())
        throw ToolFailure(why, {{"code", "invalid_value"}, {"key", key}, {"wanted", list_size(held)}, {"given", list_size(given)}});
}

// ---- object, part and height range targets (Edge, settings reach 2026-12-12) --------------------

// What a target argument names, read off the call before the UI thread sees it.
struct TargetArgs
{
    OverrideTarget target = OverrideTarget::Global;
    bool           has_object = false, has_part = false, has_range = false;
    int            object = -1, part = -1;
    double         min_z = 0, max_z = 0;
};

TargetArgs target_args(const json& args)
{
    TargetArgs out;
    const std::string word = arg_string(args, "target", "global");
    if (!parse_override_target(word, out.target))
        fail("invalid_argument", "target is global, object, part or height_range");
    out.has_object = args.is_object() && args.contains("object");
    out.has_part   = args.is_object() && args.contains("part");
    out.has_range  = args.is_object() && (args.contains("min_z") || args.contains("max_z"));
    out.object     = arg_int(args, "object", -1);
    out.part       = arg_int(args, "part", -1);
    out.min_z      = arg_double(args, "min_z", 0);
    out.max_z      = arg_double(args, "max_z", 0);
    if (out.target == OverrideTarget::Global && (out.has_object || out.has_part || out.has_range))
        fail("invalid_argument", "object, part, min_z and max_z go with target object, part or height_range");
    if (out.target != OverrideTarget::Global && arg_string(args, "scope", "process") != "process")
        fail("invalid_argument", "An object, part or height range holds process settings only: leave scope out");
    if (out.target == OverrideTarget::Part && !out.has_part)
        fail("invalid_argument", "target part needs part, the part's index in the object (settings_get target object lists them)");
    if (out.target != OverrideTarget::Part && out.has_part)
        fail("invalid_argument", "part goes with target part");
    if (out.target == OverrideTarget::HeightRange && !(args.contains("min_z") && args.contains("max_z")))
        fail("invalid_argument", "target height_range needs min_z and max_z, the range's bottom and top (settings_get target object lists them)");
    if (out.target != OverrideTarget::HeightRange && out.has_range)
        fail("invalid_argument", "min_z and max_z go with target height_range");
    return out;
}

// The settings an object, a part or a height range carries itself. UI thread.
struct Holder
{
    int          object_index = -1;
    ModelObject* object       = nullptr;
    int          part         = -1;
    ModelVolume* volume       = nullptr;
    bool         is_range     = false;
    t_layer_height_range range{0, 0};
    ModelConfig* config = nullptr;
};

json ranges_json(const ModelObject& object)
{
    json out = json::array();
    for (const auto& [range, config] : object.layer_config_ranges)
        out.push_back({{"min_z", range.first}, {"max_z", range.second}, {"overrides", config.keys()}});
    return out;
}

Holder find_holder(Plater& plater, const TargetArgs& t)
{
    if (plater.printer_technology() != ptFFF)
        fail("unsupported", "Object settings are reached for FFF printers only");
    Model& model = plater.model();
    Holder h;
    h.object_index = t.object;
    if (!t.has_object) {
        // The object selected in Prepare, as upstream's commands take it.
        std::set<int> selected;
        if (GLCanvas3D* canvas = plater.canvas3D())
            for (const auto& entry : canvas->get_selection().get_content())
                selected.insert(entry.first);
        if (selected.size() != 1)
            fail("no_target", "Give object, its index in object_list: " + std::string(selected.empty() ? "nothing is selected" : "several objects are selected"));
        h.object_index = *selected.begin();
    }
    if (h.object_index < 0 || h.object_index >= int(model.objects.size()))
        fail("no_such_object", "No object " + std::to_string(h.object_index) + ": the project has " + std::to_string(model.objects.size()));
    h.object = model.objects[size_t(h.object_index)];
    h.config = &h.object->config;
    if (t.target == OverrideTarget::Part) {
        if (t.part < 0 || t.part >= int(h.object->volumes.size()))
            fail("no_such_part", "No part " + std::to_string(t.part) + ": object " + std::to_string(h.object_index) + " has " +
                                     std::to_string(h.object->volumes.size()));
        h.part   = t.part;
        h.volume = h.object->volumes[size_t(t.part)];
        h.config = &h.volume->config;
    } else if (t.target == OverrideTarget::HeightRange) {
        constexpr double eps = 1e-4;
        for (auto& [range, config] : h.object->layer_config_ranges)
            if (std::abs(range.first - t.min_z) < eps && std::abs(range.second - t.max_z) < eps) {
                h.is_range = true;
                h.range    = range;
                h.config   = &config;
            }
        if (!h.is_range)
            throw ToolFailure("Object " + std::to_string(h.object_index) + " has no height range from " + std::to_string(t.min_z) + " to " +
                                  std::to_string(t.max_z) + " mm",
                              {{"code", "no_such_range"}, {"height_ranges", ranges_json(*h.object)}});
    }
    return h;
}

json holder_json(const Holder& h, OverrideTarget target)
{
    json out{{"target", override_target_name(target)}, {"object", h.object_index}, {"name", h.object->name}};
    if (h.volume != nullptr) {
        out["part"]      = h.part;
        out["part_name"] = h.volume->name;
    }
    if (h.is_range) {
        out["min_z"] = h.range.first;
        out["max_z"] = h.range.second;
    }
    return out;
}

const char* volume_kind(const ModelVolume& volume)
{
    if (volume.is_model_part())
        return "part";
    if (volume.is_modifier())
        return "modifier";
    if (volume.is_negative_volume())
        return "negative_volume";
    if (volume.is_support_enforcer())
        return "support_enforcer";
    if (volume.is_support_blocker())
        return "support_blocker";
    return "other";
}

// What the target prints with for `key`: its own value, else the object's (for a part or range), else the process
// preset's as edited. Null when none has the key (extruder with no override: the default filament).
json effective_value(const Holder& h, const std::string& key)
{
    if (h.config->has(key))
        return h.config->opt_serialize(key);
    if (h.config != &h.object->config && h.object->config.has(key))
        return h.object->config.opt_serialize(key);
    const DynamicPrintConfig& process = ui_bundle().prints.get_edited_preset().config;
    if (process.has(key))
        return process.opt_serialize(key);
    return nullptr;
}

json target_settings_get(const TargetArgs& t, const std::vector<std::string>& keys, bool given)
{
    Plater&  plater = ui_plater();
    Holder   h      = find_holder(plater, t);
    json     out    = holder_json(h, t.target);
    json     values = json::object(), effective = json::object(), unknown = json::array(), refused = json::array();
    const std::vector<std::string> own = h.config->keys();
    for (const std::string& key : given ? keys : own) {
        if (refused_read(key)) {
            refused.push_back(key);
            continue;
        }
        if (given && !override_target_takes(t.target, key)) {
            unknown.push_back(key);
            continue;
        }
        values[key]    = h.config->has(key) ? json(h.config->opt_serialize(key)) : json(nullptr);
        effective[key] = effective_value(h, key);
    }
    out["values"]    = std::move(values);
    out["effective"] = std::move(effective);
    out["overrides"] = own;
    if (!unknown.empty()) {
        out["unknown"] = std::move(unknown);
        out["note"]    = std::string("unknown: keys a ") + override_target_name(t.target) + " does not take";
    }
    if (!refused.empty())
        out["refused"] = std::move(refused);
    if (t.target == OverrideTarget::Object && !given) {
        json parts = json::array();
        for (size_t i = 0; i < h.object->volumes.size(); ++i) {
            const ModelVolume* volume = h.object->volumes[i];
            parts.push_back({{"part", i}, {"name", volume->name}, {"kind", volume_kind(*volume)}, {"overrides", volume->config.keys()}});
        }
        out["parts"]         = std::move(parts);
        out["height_ranges"] = ranges_json(*h.object);
    }
    return out;
}

// settings_set on an object, part or height range: everything is checked, then applied as one undo step, and the
// object list, the Process panel and the print learn of it as after an edit in the object's settings.
json target_settings_set(const TargetArgs& t, const std::vector<std::pair<std::string, std::optional<std::string>>>& pairs)
{
    Plater& plater = ui_plater();
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: wait for it (app_wait) first");
    Holder             h = find_holder(plater, t);
    DynamicPrintConfig parsed;
    const int          filaments = int(ui_bundle().filament_presets.size());
    for (const auto& [key, text] : pairs) {
        if (!override_target_takes(t.target, key))
            throw ToolFailure(key + " is not a setting a " + std::string(override_target_name(t.target)) + " takes",
                              {{"code", "unknown_key"}, {"key", key}, {"target", override_target_name(t.target)}});
        if (!text) {
            if (override_key_required(t.target, key))
                throw ToolFailure("A height range always keeps its layer_height", {{"code", "refused_key"}, {"key", key}, {"class", "required"}});
            continue;
        }
        try {
            parsed.set_deserialize_strict(key, *text);
        } catch (const std::exception& e) {
            throw ToolFailure("Bad value for " + key + ": " + e.what(), {{"code", "invalid_value"}, {"key", key}});
        }
        // An override starts as a copy of the process's list, so it is as long; one there already may be longer.
        const ConfigOption* own     = h.config->has(key) ? h.config->option(key) : nullptr;
        const ConfigOption* process = ui_bundle().prints.get_edited_preset().config.option(key);
        refuse_shorter_list(key, list_size(own) > list_size(process) ? own : process, parsed.option(key));
        if (key == "extruder") {
            const int slot = parsed.opt_int("extruder");
            if (slot < 0 || slot > filaments)
                throw ToolFailure("extruder is a filament from 1 to " + std::to_string(filaments) + ", or 0 for the default",
                                  {{"code", "invalid_value"}, {"key", key}});
        }
    }
    plater.take_snapshot(pairs.size() == 1 ? "Change Option " + pairs.front().first : std::string("Change Options"));
    json removed = json::array();
    for (const auto& [key, text] : pairs) {
        if (!text) {
            if (h.config->erase(key))
                removed.push_back(key);
        } else {
            h.config->set_key_value(key, parsed.option(key)->clone());
        }
    }
    ObjectList* list = wxGetApp().obj_list();
    if (list != nullptr)
        list->object_config_options_changed({h.object, h.volume});
    if (ParamsPanel* panel = wxGetApp().params_panel())
        panel->notify_object_config_changed();
    plater.changed_object(h.object_index);
    // The object's tab shows the new values when it is on screen.
    if (list != nullptr)
        list->part_selection_changed();

    json out = holder_json(h, t.target), values = json::object();
    for (const auto& [key, text] : pairs)
        values[key] = h.config->has(key) ? json(h.config->opt_serialize(key)) : json(nullptr);
    out["values"]    = std::move(values);
    out["overrides"] = h.config->keys();
    if (!removed.empty())
        out["removed"] = std::move(removed);
    return out;
}

// Edge (mcp gaps PR-01 review fix): the vendor ids vendor_list enumerates, the only ones preset_add_system takes (it
// uses the id as a file and folder name). The vendors loaded into the data folder, and the stems of the app's
// resources/profiles/*.json except the filament library, "blacklist" and "Custom".
std::vector<std::string> system_vendor_ids(PresetBundle& bundle)
{
    namespace fs = boost::filesystem;
    std::vector<std::string> ids;
    for (const auto& [vendor_id, profile] : bundle.vendors)
        if (profile.valid() && vendor_id != PresetBundle::ORCA_FILAMENT_LIBRARY)
            ids.push_back(vendor_id);
    const fs::path            rsrc = fs::path(resources_dir()) / "profiles";
    boost::system::error_code ec;
    if (!fs::is_directory(rsrc, ec))
        return ids;
    for (fs::directory_iterator it(rsrc, ec), end; !ec && it != end; it.increment(ec)) {
        boost::system::error_code ig;
        if (!fs::is_regular_file(it->path(), ig) || it->path().extension() != ".json")
            continue;
        const std::string stem = it->path().stem().string();
        if (stem == PresetBundle::ORCA_FILAMENT_LIBRARY || stem == "blacklist" || stem == "Custom")
            continue;
        ids.push_back(stem);
    }
    return ids;
}

} // namespace

json preset_selection_json()
{
    PresetBundle& bundle = ui_bundle();
    json          out    = selection_json(bundle);
    json          external = json::array();
    const std::pair<const char*, PresetCollection*> kinds[] = {{"printer", &bundle.printers}, {"process", &bundle.prints}, {"filament", &bundle.filaments}};
    for (const auto& [type, presets] : kinds)
        if (presets->get_selected_preset().is_external)
            external.push_back(type);
    out["external"] = std::move(external);
    return out;
}

void register_preset_tools(CommandCatalog& catalog)
{
    NativeCommand vendors = inspect_tool(
        "vendor_list", L("List system vendors"),
        "System printer vendors: those already loaded into this scratch datadir (`installed: true`, with models and "
        "enabled nozzle variants) and those still only in the app's resources (`installed: false`; call "
        "`preset_add_system` to copy them into the datadir and enable models). The filament library is omitted. "
        "`query` keeps vendors or models whose id or name contains the text, case ignored.",
        object_schema({{"query", prop("string", "Keep vendors or models containing this text.")}}),
        [](const json& args, ToolContext& ctx) {
            std::string query = arg_string(args, "query");
            std::transform(query.begin(), query.end(), query.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
            return ToolResult::ok(ctx.run_ui([query] {
                PresetBundle& bundle = ui_bundle();
                AppConfig*    conf   = wxGetApp().app_config;
                if (conf == nullptr)
                    fail("not_ready", "The app config is not up yet");
                json               vendors = json::array();
                std::set<std::string> listed;
                auto matches_query = [&query](std::string a, std::string b = {}) {
                    if (query.empty())
                        return true;
                    std::transform(a.begin(), a.end(), a.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
                    std::transform(b.begin(), b.end(), b.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
                    return a.find(query) != std::string::npos || (!b.empty() && b.find(query) != std::string::npos);
                };
                for (const auto& [vendor_id, profile] : bundle.vendors) {
                    if (!profile.valid() || vendor_id == PresetBundle::ORCA_FILAMENT_LIBRARY)
                        continue;
                    json models = json::array();
                    for (const auto& m : profile.models) {
                        if (m.technology != ptFFF)
                            continue;
                        if (!matches_query(m.id, m.name) && !matches_query(vendor_id, profile.name))
                            continue;
                        json variants = json::array();
                        int  enabled  = 0;
                        for (const auto& v : m.variants) {
                            const bool on = conf->get_variant(vendor_id, m.id, v.name);
                            if (on)
                                ++enabled;
                            variants.push_back({{"nozzle", v.name}, {"enabled", on}});
                        }
                        models.push_back({{"id", m.id},
                                          {"name", m.name},
                                          {"variants", std::move(variants)},
                                          {"enabled_count", enabled}});
                    }
                    if (!matches_query(vendor_id, profile.name) && models.empty())
                        continue;
                    vendors.push_back({{"id", vendor_id},
                                       {"name", profile.name},
                                       {"installed", true},
                                       {"models", std::move(models)}});
                    listed.insert(vendor_id);
                }
                // Vendors shipped in resources but not yet copied into this scratch system/ folder.
                namespace fs = boost::filesystem;
                const fs::path rsrc = fs::path(resources_dir()) / "profiles";
                if (fs::is_directory(rsrc)) {
                    for (fs::directory_iterator it(rsrc), end; it != end; ++it) {
                        if (!fs::is_regular_file(it->path()) || it->path().extension() != ".json")
                            continue;
                        const std::string vendor_id = it->path().stem().string();
                        if (vendor_id == PresetBundle::ORCA_FILAMENT_LIBRARY || vendor_id == "blacklist" ||
                            vendor_id == "Custom" || listed.count(vendor_id))
                            continue;
                        std::string display = vendor_id;
                        try {
                            boost::nowide::ifstream ifs(it->path().string());
                            json                    root;
                            ifs >> root;
                            if (root.contains("name") && root["name"].is_string())
                                display = root["name"].get<std::string>();
                        } catch (...) {}
                        if (!matches_query(vendor_id, display))
                            continue;
                        vendors.push_back({{"id", vendor_id},
                                           {"name", display},
                                           {"installed", false},
                                           {"models", json::array()}});
                    }
                }
                return json{{"vendors", std::move(vendors)}};
            }));
        });
    vendors.group = "Presets";
    catalog.add(vendors);

    NativeCommand add_system = change_tool(
        "preset_add_system", L("Enable system printer"), "Presets",
        "Enable one or more system printer models in this scratch datadir (what the Printer Selection wizard writes "
        "into EdgeSlicer.conf's models list), so their presets become visible to `preset_list` / `preset_select` "
        "without a restart. If the vendor is not yet in the datadir's system folder (`vendor_list` shows "
        "`installed: false`), it is copied from the app's resources first (same as the wizard). `vendor` is the "
        "bundle id (\"BBL\", \"Elegoo\", \"Snapmaker\", …). With only `vendor`, every FFF model is enabled. With "
        "`model`, that model alone (id or display name). `nozzle` limits to one diameter (default: every nozzle). "
        "Default materials of newly enabled models are marked installed. Does not select a printer; call "
        "`preset_select` afterwards. Refused while a slice runs. `vendor` must be an id `vendor_list` gives, spelled "
        "exactly (no_such_vendor otherwise). Copying in a new vendor reloads every preset, so with unsaved preset "
        "edits it is refused (unsaved_changes) unless `unsaved` is \"discard\". Not undoable. In a test copy every "
        "system printer's address, URL, credential, certificate, port name and serial number keys are emptied when "
        "presets load (host_type stays), so an installed printer points nowhere.",
        object_schema({{"vendor", prop("string", "Vendor bundle id from vendor_list (BBL, Elegoo, …).")},
                       {"model", prop("string", "One printer model id or name; omit to enable every FFF model of the vendor.")},
                       {"nozzle", prop("string", "One nozzle diameter such as \"0.4\"; omit to enable every nozzle of the model(s).")},
                       {"unsaved", enum_prop({"refuse", "discard"}, "Unsaved preset edits when a new vendor is loaded: refuse (default) or discard them.")}},
                      {"vendor"}),
        [](const json& args, ToolContext& ctx) {
            const std::string vendor  = arg_string(args, "vendor");
            const std::string model   = arg_string(args, "model");
            const std::string nozzle  = arg_string(args, "nozzle");
            const std::string unsaved = arg_string(args, "unsaved", "refuse");
            return ToolResult::ok(ctx.run_ui([vendor, model, nozzle, unsaved] {
                namespace fs = boost::filesystem;
                Plater&       plater = ui_plater();
                PresetBundle& bundle = ui_bundle();
                AppConfig*    conf   = wxGetApp().app_config;
                if (conf == nullptr)
                    fail("not_ready", "The app config is not up yet");
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                if (vendor.empty())
                    fail("invalid_argument", "vendor is required");
                if (vendor == PresetBundle::ORCA_FILAMENT_LIBRARY)
                    fail("invalid_argument", "ORCA filament library is not a printer vendor");
                // Review fix: the id becomes a file and folder name below (resources/profiles/<id>.json,
                // <datadir>/system/<id>, removed and re-created by install_bundles_rsrc). Only an id vendor_list
                // enumerates, spelled exactly, gets past this line; nothing before it asks the file system.
                if (const FileRefusal refusal = check_vendor_id(vendor, system_vendor_ids(bundle)))
                    fail(refusal.code, refusal.message);

                bool installed_bundle = false;
                if (bundle.vendors.find(vendor) == bundle.vendors.end() || !bundle.vendors.find(vendor)->second.valid()) {
                    // Loading the new vendor rebuilds every preset collection, which drops unsaved preset edits:
                    // refuse as preset_select does, unless the caller said to drop them.
                    if (unsaved != "discard" &&
                        (bundle.printers.current_is_dirty() || bundle.prints.current_is_dirty() || bundle.filaments.current_is_dirty()))
                        throw ToolFailure("The presets have unsaved edits that loading a new vendor would drop. Pass unsaved: "
                                          "\"discard\" to drop them.",
                                          {{"code", "unsaved_changes"}, {"dirty", dirty_json(bundle)}});
                    const fs::path rsrc_json = fs::path(resources_dir()) / "profiles" / (vendor + ".json");
                    if (!fs::exists(rsrc_json))
                        fail("no_such_vendor", "No system vendor \"" + vendor + "\" in resources: see vendor_list");
                    PresetUpdater* updater = wxGetApp().get_preset_updater();
                    if (updater == nullptr)
                        fail("not_ready", "The preset updater is not up yet");
                    if (!updater->install_bundles_rsrc(std::vector<std::string>{vendor}, false))
                        fail("install_failed", "Could not copy vendor \"" + vendor + "\" from resources into this datadir");
                    // Reload system+user presets so the new vendor is in the bundle; selection follows app_config.
                    bundle.load_presets(*conf, ForwardCompatibilitySubstitutionRule::Enable);
                    wxGetApp().load_current_presets(false, false);
                    installed_bundle = true;
                }

                const auto vit = bundle.vendors.find(vendor);
                if (vit == bundle.vendors.end() || !vit->second.valid())
                    fail("no_such_vendor", "Vendor \"" + vendor + "\" did not load after install: see vendor_list");
                const VendorProfile& profile = vit->second;

                std::vector<const VendorProfile::PrinterModel*> targets;
                for (const auto& m : profile.models) {
                    if (m.technology != ptFFF)
                        continue;
                    if (!model.empty() && m.id != model && m.name != model)
                        continue;
                    targets.push_back(&m);
                }
                if (targets.empty()) {
                    if (!model.empty())
                        fail("no_such_model",
                             "Vendor \"" + vendor + "\" has no FFF model \"" + model + "\": see vendor_list");
                    fail("no_such_model", "Vendor \"" + vendor + "\" has no FFF models");
                }

                json enabled = json::array();
                int  newly   = 0;
                for (const VendorProfile::PrinterModel* m : targets) {
                    std::vector<std::string> nozzles;
                    for (const auto& v : m->variants) {
                        if (!nozzle.empty() && v.name != nozzle)
                            continue;
                        nozzles.push_back(v.name);
                    }
                    if (nozzles.empty()) {
                        if (!nozzle.empty() && !model.empty())
                            fail("no_such_nozzle",
                                 "Model \"" + m->id + "\" has no nozzle \"" + nozzle + "\": see vendor_list");
                        continue;
                    }
                    json model_nozzles = json::array();
                    for (const std::string& n : nozzles) {
                        const bool was = conf->get_variant(vendor, m->id, n);
                        conf->set_variant(vendor, m->id, n, true);
                        if (!was)
                            ++newly;
                        model_nozzles.push_back(n);
                    }
                    enabled.push_back({{"vendor", vendor}, {"model", m->id}, {"name", m->name}, {"nozzles", std::move(model_nozzles)}});
                }
                if (enabled.empty())
                    fail("no_such_nozzle", "No matching nozzle variants to enable");

                bundle.load_installed_printers(*conf);
                bundle.refresh_enabled_presets(*conf);
                conf->save();

                Sidebar& sidebar = wxGetApp().sidebar();
                sidebar.update_presets(Preset::TYPE_PRINTER);
                sidebar.update_presets(Preset::TYPE_FILAMENT);
                sidebar.update_presets(Preset::TYPE_PRINT);
                if (installed_bundle)
                    wxGetApp().load_current_presets(false, false);

                int visible_printers = 0;
                for (const Preset& p : bundle.printers)
                    if (p.is_visible && p.is_system)
                        ++visible_printers;

                return json{{"enabled", std::move(enabled)},
                            {"newly_enabled_variants", newly},
                            {"installed_bundle", installed_bundle},
                            {"system_printers_visible", visible_printers},
                            {"selection", selection_json(bundle)}};
            }));
        });
    catalog.add(add_system);

    NativeCommand list = inspect_tool(
        "preset_list", L("List presets"),
        "The presets of one type the selectors offer (shown, and fitting the selected printer for process and "
        "filament): name, system (it ships with the app), selected. `selection` gives the selected printer and "
        "process, the filament of each slot, and which of the three have unsaved edits. `query` keeps names that "
        "contain the text, case ignored; at most `limit` (default 200) names come back, `omitted` says how many "
        "more there are.",
        object_schema({{"type", enum_prop({"printer", "process", "filament"}, "Which presets.")},
                       {"query", prop("string", "Keep names containing this text.")},
                       {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000}, {"description", "Most names to list; default 200."}}}},
                      {"type"}),
        [](const json& args, ToolContext& ctx) {
            const std::string type  = arg_string(args, "type");
            std::string       query = arg_string(args, "query");
            std::transform(query.begin(), query.end(), query.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
            const int limit = std::clamp(arg_int(args, "limit", 200), 1, 2000);
            return ToolResult::ok(ctx.run_ui([type, query, limit] {
                const Preset::Type kind     = preset_type(type);
                PresetBundle&      bundle   = ui_bundle();
                PresetCollection&  presets  = preset_collection(bundle, kind);
                const std::string  selected = presets.get_selected_preset_name();
                json               names    = json::array();
                int                omitted  = 0;
                for (auto it = presets.begin(); it != presets.end(); ++it) {
                    const Preset& preset = *it;
                    if (preset.name != selected && (!preset.is_visible || (kind != Preset::TYPE_PRINTER && !preset.is_compatible)))
                        continue;
                    if (!query.empty()) {
                        std::string lower = preset.name;
                        std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
                        if (lower.find(query) == std::string::npos)
                            continue;
                    }
                    if (int(names.size()) >= limit) {
                        ++omitted;
                        continue;
                    }
                    names.push_back({{"name", preset.name}, {"system", preset.is_system}, {"selected", preset.name == selected}});
                }
                return json{{"type", type}, {"presets", std::move(names)}, {"omitted", omitted}, {"selection", selection_json(bundle)}};
            }));
        });
    list.group = "Presets";
    catalog.add(list);

    NativeCommand select = change_tool(
        "preset_select", L("Select preset"), "Presets",
        "Select a printer, process or filament preset by the name preset_list gives, as its selector does. For a "
        "filament, `slot` (from 0, default 0) is the filament slot. The app would ask what to do with unsaved edits of "
        "the preset it leaves; this command never asks: `unsaved` is \"refuse\" (default: fail with code "
        "unsaved_changes), \"discard\" (edits of a preset that gets replaced are dropped; edits of one that stays, as a filament that still "
        "fits the new printer, stay) or \"keep\" (carry the edits over to the new preset, where they stay unsaved). "
        "A process or filament preset that does not fit the selected printer is refused with code incompatible, as "
        "the selector does not offer it. "
        "Selecting a printer can change the process and the filaments to ones that fit it, and the app carries the "
        "process settings over to the new printer's process, which then shows as modified: the reply's `selection` "
        "says what is selected and modified afterwards. A printer preset may name a printer's address; agent test mode refuses "
        "every contact with it.",
        object_schema({{"type", enum_prop({"printer", "process", "filament"}, "Which preset.")},
                       {"name", prop("string", "The preset's name.")},
                       {"slot", {{"type", "integer"}, {"minimum", 0}, {"description", "Filament slot, from 0; default 0."}}},
                       {"unsaved", enum_prop({"refuse", "discard", "keep"}, "What to do with unsaved edits; default refuse.")}},
                      {"type", "name"}),
        [](const json& args, ToolContext& ctx) {
            const std::string type    = arg_string(args, "type");
            const std::string name    = arg_string(args, "name");
            const int         slot    = arg_int(args, "slot", 0);
            const std::string unsaved = arg_string(args, "unsaved", "refuse");
            return ToolResult::ok(ctx.run_ui([type, name, slot, unsaved] {
                const Preset::Type kind    = preset_type(type);
                Plater&            plater  = ui_plater();
                PresetBundle&      bundle  = ui_bundle();
                PresetCollection&  presets = preset_collection(bundle, kind);
                Sidebar&           sidebar = wxGetApp().sidebar();
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                const Preset* found = presets.find_preset(name, false);
                if (found == nullptr || !found->is_visible)
                    fail("no_such_preset", "No " + type + " preset named \"" + name + "\" is offered: see preset_list");
                if (kind == Preset::TYPE_FILAMENT && (slot < 0 || slot >= int(bundle.filament_presets.size())))
                    fail("no_such_slot", "No filament slot " + std::to_string(slot) + ": there are " + std::to_string(bundle.filament_presets.size()));
                const bool same = kind == Preset::TYPE_FILAMENT ? bundle.filament_presets[size_t(slot)] == name : presets.get_selected_preset_name() == name;
                if (same)
                    return json{{"changed", false}, {"selection", selection_json(bundle)}};
                // What the sidebar's selector offers (PlaterPresetComboBox::update): a preset that fits the selected
                // printer, and for a filament one cut for the nozzle of its slot. The one selected is always offered,
                // which is the case above.
                if (!found->is_compatible)
                    fail("incompatible", "That " + type + " preset does not fit the selected printer: preset_list gives the ones that do");
                if (kind == Preset::TYPE_FILAMENT && !filament_preset_fits_slot(*found, bundle.printers, unsigned(slot + 1)))
                    fail("incompatible", "That filament preset is not for the nozzle of slot " + std::to_string(slot));
                // The Filament tab shows one preset; its unsaved edits are this slot's when the slot holds that preset.
                const bool slot_holds_edited = kind == Preset::TYPE_FILAMENT &&
                                               bundle.filament_presets[size_t(slot)] == bundle.filaments.get_selected_preset_name();

                // A printer change can replace the process and the filaments too, and a process change the filament,
                // so their edits count.
                const bool dirty = presets.current_is_dirty() || (kind == Preset::TYPE_PRINTER && bundle.prints.current_is_dirty()) ||
                                   (kind != Preset::TYPE_FILAMENT && bundle.filaments.current_is_dirty());
                if (dirty && unsaved == "refuse")
                    throw ToolFailure("The presets have unsaved edits. Pass unsaved: \"discard\" to drop them or \"keep\" to carry them over.",
                                      {{"code", "unsaved_changes"}, {"dirty", dirty_json(bundle)}});
                const bool               keep = unsaved == "keep";
                const DynamicPrintConfig printer_edits  = keep && kind == Preset::TYPE_PRINTER ? unsaved_edits(bundle.printers) : DynamicPrintConfig();
                const DynamicPrintConfig process_edits  = keep && kind != Preset::TYPE_FILAMENT ? unsaved_edits(bundle.prints) : DynamicPrintConfig();
                const DynamicPrintConfig filament_edits = keep ? unsaved_edits(bundle.filaments) : DynamicPrintConfig();
                auto                     put_back       = [](Preset::Type t, const DynamicPrintConfig& edits) {
                    if (!edits.empty())
                        preset_tab(t).load_config(edits);
                };

                if (kind == Preset::TYPE_PRINTER) {
                    bundle.physical_printers.unselect_printer();
                    // force_select: no dialog; a process or filament that does not fit is replaced.
                    preset_tab(kind).select_preset(name, false, "", true);
                    put_back(Preset::TYPE_PRINTER, printer_edits);
                    put_back(Preset::TYPE_PRINT, process_edits);
                    put_back(Preset::TYPE_FILAMENT, filament_edits);
                    ui_plater().on_config_change(bundle.full_config());
                    wxGetApp().app_config->set("preferred_printer", bundle.printers.get_selected_preset_name());
                    sidebar.update_all_preset_comboboxes(true);
                    sidebar.update_nozzle_settings(true);
                } else if (kind == Preset::TYPE_PRINT) {
                    preset_tab(kind).select_preset(name, false, "", true);
                    put_back(Preset::TYPE_PRINT, process_edits);
                    put_back(Preset::TYPE_FILAMENT, filament_edits);
                    ui_plater().on_config_change(bundle.full_config());
                } else {
                    // The steps of Plater::priv::on_select_preset for a filament, with force on the tab.
                    auto& combos = sidebar.combos_filament();
                    bundle.set_filament_preset(slot, name);
                    ui_plater().update_project_dirty_from_presets();
                    bundle.export_selections(*wxGetApp().app_config);
                    sidebar.update_dynamic_filament_list();
                    sidebar.update_color_mix_panel();
                    if (sidebar.is_multifilament() && slot < int(combos.size())) {
                        combos[size_t(slot)]->update();
                        // The app leaves the Filament tab on the preset it showed. When that was this slot's, its
                        // edits would stay behind on a preset the slot no longer uses: the tab follows the slot, and
                        // the edits are carried over or dropped as asked.
                        if (slot_holds_edited && dirty) {
                            preset_tab(kind).select_preset(name, false, "", true);
                            put_back(Preset::TYPE_FILAMENT, filament_edits);
                        }
                    } else {
                        preset_tab(kind).select_preset(name, false, "", true);
                        put_back(Preset::TYPE_FILAMENT, filament_edits);
                    }
                    ui_plater().on_config_change(bundle.full_config());
                }
                return json{{"changed", true}, {"selection", selection_json(ui_bundle())}};
            }));
        });
    catalog.add(select);

    // Edge, settings reach (2026-12-12): upstream's target, object, part, min_z and max_z arguments.
    const json target_prop = enum_prop({"global", "object", "part", "height_range"},
                                       "Where they apply: global (default), the selected preset of `scope`; object, part or height_range, the "
                                       "settings an object, one of its parts or modifiers, or one of its height ranges carries itself (process "
                                       "settings, and extruder: its filament).");
    const json object_prop = {{"type", "integer"},
                              {"minimum", 0},
                              {"description", "Object index from object_list, for target object, part and height_range; default the one "
                                              "object selected in Prepare."}};
    const json part_prop   = {{"type", "integer"}, {"minimum", 0}, {"description", "Target part: the part's index in the object (settings_get target object lists them)."}};
    const json min_z_prop  = {{"type", "number"}, {"minimum", 0}, {"description", "Target height_range: the range's bottom, mm."}};
    const json max_z_prop  = {{"type", "number"}, {"minimum", 0}, {"description", "Target height_range: the range's top, mm."}};

    NativeCommand get = inspect_tool(
        "settings_get", L("Read settings"),
        "Read settings of the selected printer, process (default) or filament preset as the app holds them now, "
        "unsaved edits included. `keys` names the settings (their config names, as in a saved preset: layer_height, "
        "wall_loops, sparse_infill_density, ...); without it the reply holds the settings with unsaved edits. Values are "
        "text in the form a preset file has them (a per-filament or per-extruder setting is a comma-separated list). "
        "`modified` lists the keys with unsaved edits. A filament's settings are those of the preset the Filament "
        "tab shows (`preset`). The keys that hold a printer's credentials, its certificate file or its serial number are not read, nor an "
        "address that carries a user name or password: the reply lists them under `refused`.\n"
        "With `target` object, part or height_range it reads what that object, part or height range carries itself: "
        "`values` (its own value, null where it has none), `effective` (what it prints with: its own, else the object's, "
        "else the process preset's) and `overrides` (every key it sets). Without `keys`, `values` holds its overrides, and "
        "an object's reply lists its `parts` (index, name, kind, overrides) and `height_ranges` (min_z, max_z, "
        "overrides). A key the target does not take goes to `unknown`. The project's own keys (wipe_tower_x / "
        "wipe_tower_y, flush_volumes_matrix, flush_multiplier, filament_map*) are read with project_get_settings.",
        object_schema({{"scope", enum_prop({"printer", "process", "filament"}, "Which preset; default process.")},
                       {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 200}, {"description", "Setting names; default: the modified ones."}}},
                       {"target", target_prop},
                       {"object", object_prop},
                       {"part", part_prop},
                       {"min_z", min_z_prop},
                       {"max_z", max_z_prop}}),
        [](const json& args, ToolContext& ctx) {
            const std::string        scope = arg_string(args, "scope", "process");
            const TargetArgs         t     = target_args(args);
            std::vector<std::string> keys;
            const bool               given = args.is_object() && args.contains("keys");
            if (given)
                for (const json& key : args["keys"])
                    keys.push_back(key.is_string() ? key.get<std::string>() : std::string());
            if (t.target != OverrideTarget::Global)
                return ToolResult::ok(ctx.run_ui([t, keys, given] { return target_settings_get(t, keys, given); }));
            return ToolResult::ok(ctx.run_ui([scope, keys, given] {
                PresetBundle&            bundle   = ui_bundle();
                PresetCollection&        presets  = preset_collection(bundle, preset_type(scope));
                const Preset&            edited   = presets.get_edited_preset();
                std::vector<std::string> modified = presets.current_is_dirty() ? presets.current_dirty_options() : std::vector<std::string>();
                json                     values   = json::object();
                json                     unknown  = json::array();
                json                     refused  = json::array();
                for (const std::string& key : given ? keys : modified) {
                    if (refused_read(key)) {
                        refused.push_back(key);
                        continue;
                    }
                    const ConfigOption* option = edited.config.option(key);
                    if (option == nullptr) {
                        unknown.push_back(key);
                        continue;
                    }
                    const std::string value = edited.config.opt_serialize(key);
                    if (refused_read_value(key, value)) {
                        refused.push_back(key);
                        continue;
                    }
                    values[key] = value;
                }
                json out{{"scope", scope}, {"preset", edited.name}, {"values", std::move(values)}, {"modified", modified}};
                if (!unknown.empty())
                    out["unknown"] = std::move(unknown);
                if (!refused.empty())
                    out["refused"] = std::move(refused);
                return out;
            }));
        });
    get.group = "Presets";
    catalog.add(get);

    NativeCommand set = change_tool(
        "settings_set", L("Change settings"), "Presets",
        "Change settings of the selected printer, process (default) or filament preset, as edits in its settings tab "
        "do: they stay unsaved edits of that preset (settings_get lists them as `modified`), and nothing is saved as a "
        "preset. An undo does not revert a preset-scoped change (same as the app: preset edits are outside the project "
        "undo stack). `values` maps setting names to values: text in the form a preset file has, or a number, a "
        "boolean, or a list for a setting with one value per extruder or flow type (settings_get shows how many): give them "
        "all, a shorter list drops the others' values and is refused in agent test mode (invalid_value, the count in `wanted`). "
        "All are checked before any is applied. "
        "Refused, with code refused_key and the key's class: where a printer is reached (print_host, host_type, "
        "printhost_*, ...), what runs a program (post_process*, plugin keys) and files the app opens by itself "
        "(bed_custom_model, bed_custom_texture). The app's own preferences are not settings of a preset and cannot be "
        "reached. If a value makes the app ask something (a setting that conflicts with another), the reply is "
        "blocked_by_dialog: answer with dialog_answer, then app_wait the job. A slice made earlier is no longer "
        "current afterwards.\n"
        "With `target` object, part or height_range it sets what that object, part or height range carries itself, as "
        "its settings in Prepare's object list do: the keys it takes (process settings: an object's object and region "
        "settings, a part's region and part support settings, a height range's layer_height and region settings; and "
        "extruder, its filament from 1, 0 for the default). null removes an override (a height range keeps its "
        "layer_height). One undo step (undo reverts it); the object list shows the object's settings row. Refused "
        "with unknown_key: a key the target does not take. The project's own keys (wipe_tower_x / wipe_tower_y, "
        "flush_volumes_matrix, flush_multiplier, filament_map*, curr_bed_type, filament_colour) are set with project_set_settings, and refused here "
        "with code project_key.",
        object_schema({{"scope", enum_prop({"printer", "process", "filament"}, "Which preset; default process.")},
                       {"values", {{"type", "object"}, {"minProperties", 1}, {"maxProperties", 100}, {"description", "Setting name to value; null removes an object's override."}}},
                       {"target", target_prop},
                       {"object", object_prop},
                       {"part", part_prop},
                       {"min_z", min_z_prop},
                       {"max_z", max_z_prop}},
                      {"values"}),
        [](const json& args, ToolContext& ctx) {
            const std::string scope  = arg_string(args, "scope", "process");
            const TargetArgs  t      = target_args(args);
            const json        values = args.at("values");
            if (!values.is_object() || values.empty())
                fail("invalid_argument", "values maps setting names to values");
            std::vector<std::pair<std::string, std::optional<std::string>>> pairs;
            for (auto it = values.begin(); it != values.end(); ++it) {
                const std::string cls = refused_write_class(it.key());
                if (!cls.empty())
                    throw ToolFailure("settings_set does not change " + it.key() + ": " + refused_class_reason(cls),
                                      {{"code", "refused_key"}, {"key", it.key()}, {"class", cls}});
                if (is_project_setting_key(it.key()))
                    throw ToolFailure(it.key() + " is a project setting: use project_set_settings {values}",
                                      {{"code", "project_key"}, {"key", it.key()}});
                if (it.value().is_null()) {
                    if (t.target == OverrideTarget::Global)
                        fail("invalid_value", it.key() + ": null removes an object's override; a preset's setting takes a value");
                    pairs.emplace_back(it.key(), std::nullopt);
                } else
                    pairs.emplace_back(it.key(), setting_text(it.key(), it.value()));
            }
            if (t.target != OverrideTarget::Global)
                return ToolResult::ok(ctx.run_ui([t, pairs] { return target_settings_set(t, pairs); }));
            return ToolResult::ok(ctx.run_ui([scope, pairs] {
                const Preset::Type kind    = preset_type(scope);
                Plater&            plater  = ui_plater();
                PresetBundle&      bundle  = ui_bundle();
                PresetCollection&  presets = preset_collection(bundle, kind);
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                const Preset&      edited = presets.get_edited_preset();
                DynamicPrintConfig config;
                for (const auto& [key, text] : pairs) {
                    if (!print_config_def.has(key) || !edited.config.has(key))
                        throw ToolFailure(key + " is not a setting of the " + scope + " preset", {{"code", "unknown_key"}, {"key", key}});
                    try {
                        config.set_deserialize_strict(key, *text);
                    } catch (const std::exception& e) {
                        throw ToolFailure("Bad value for " + key + ": " + e.what(), {{"code", "invalid_value"}, {"key", key}});
                    }
                    refuse_shorter_list(key, edited.config.option(key), config.option(key));
                }
                Tab& tab = preset_tab(kind);
                tab.load_config(config);
                tab.refresh_page_rows(); // load_config() leaves the rows of the open page as they were
                ui_plater().on_config_change(config);
                PresetCollection& now    = preset_collection(ui_bundle(), kind);
                json              result = json::object();
                for (const auto& [key, text] : pairs)
                    result[key] = now.get_edited_preset().config.opt_serialize(key);
                return json{{"scope", scope},
                            {"preset", now.get_edited_preset().name},
                            {"values", std::move(result)},
                            {"modified", now.current_is_dirty() ? now.current_dirty_options() : std::vector<std::string>()}};
            }));
        });
    catalog.add(set);
}

}}} // namespace Slic3r::GUI::Mcp
