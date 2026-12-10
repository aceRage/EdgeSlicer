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
// Not ported: preset_save / rename / delete / install, the filament slot commands, the Preferences commands
// (preferences_get / preferences_set), object and plate settings.

#include "libslic3r/AsciiCtype.hpp"
#include "slic3r/GUI/Mcp/McpSettingRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <exception>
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

} // namespace

void register_preset_tools(CommandCatalog& catalog)
{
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

    NativeCommand get = inspect_tool(
        "settings_get", L("Read settings"),
        "Read settings of the selected printer, process (default) or filament preset as the app holds them now, "
        "unsaved edits included. `keys` names the settings (their config names, as in a saved preset: layer_height, "
        "wall_loops, sparse_infill_density, ...); without it the reply holds the settings with unsaved edits. Values are "
        "text in the form a preset file has them (a per-filament or per-extruder setting is a comma-separated list). "
        "`modified` lists the keys with unsaved edits. A filament's settings are those of the preset the Filament "
        "tab shows (`preset`). The keys that hold a printer's credentials, its certificate file or its serial number are not read, nor an "
        "address that carries a user name or password: the reply lists them under `refused`.",
        object_schema({{"scope", enum_prop({"printer", "process", "filament"}, "Which preset; default process.")},
                       {"keys", {{"type", "array"}, {"items", {{"type", "string"}}}, {"maxItems", 200}, {"description", "Setting names; default: the modified ones."}}}}),
        [](const json& args, ToolContext& ctx) {
            const std::string        scope = arg_string(args, "scope", "process");
            std::vector<std::string> keys;
            const bool               given = args.is_object() && args.contains("keys");
            if (given)
                for (const json& key : args["keys"])
                    keys.push_back(key.is_string() ? key.get<std::string>() : std::string());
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
        "preset. `values` maps setting names to values: text in the form a preset file has, or a number, a boolean, or a "
        "list for a per-filament or per-extruder setting. All are checked before any is applied. Refused, with code "
        "refused_key and the key's class: where a printer is reached (print_host, host_type, printhost_*, ...), what "
        "runs a program (post_process*, plugin keys) and files the app opens by itself (bed_custom_model, "
        "bed_custom_texture). The app's own preferences are not settings of a preset and cannot be reached. If a "
        "value makes the app ask something (a setting that conflicts with another), the reply is blocked_by_dialog: "
        "answer with dialog_answer, then app_wait the job. A slice made earlier is no longer current afterwards.",
        object_schema({{"scope", enum_prop({"printer", "process", "filament"}, "Which preset; default process.")},
                       {"values", {{"type", "object"}, {"minProperties", 1}, {"maxProperties", 100}, {"description", "Setting name to value."}}}},
                      {"values"}),
        [](const json& args, ToolContext& ctx) {
            const std::string scope  = arg_string(args, "scope", "process");
            const json        values = args.at("values");
            if (!values.is_object() || values.empty())
                fail("invalid_argument", "values maps setting names to values");
            std::vector<std::pair<std::string, std::string>> pairs;
            for (auto it = values.begin(); it != values.end(); ++it) {
                const std::string cls = refused_write_class(it.key());
                if (!cls.empty())
                    throw ToolFailure("settings_set does not change " + it.key() + ": " + refused_class_reason(cls),
                                      {{"code", "refused_key"}, {"key", it.key()}, {"class", cls}});
                pairs.emplace_back(it.key(), setting_text(it.key(), it.value()));
            }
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
                        config.set_deserialize_strict(key, text);
                    } catch (const std::exception& e) {
                        throw ToolFailure("Bad value for " + key + ": " + e.what(), {{"code", "invalid_value"}, {"key", key}});
                    }
                }
                preset_tab(kind).load_config(config);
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
