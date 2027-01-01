// Edge, the MCP "settings reach" (owner go 2026-12-12): the Process panel's Global / Objects switch and its page strip
// (settings_list_pages, settings_page_select), and the prime tower's place on a plate (project_get_settings,
// project_set_settings). Upstream (OrcaSlicer #17819) has commands of these names; these are EdgeSlicer's own cut:
//
//  - settings_list_pages lists the pages each settings tab of the Process panel shows, which tab is on screen and
//    which page is picked, instead of upstream's pages-and-groups index of a settings type.
//  - settings_page_select does what clicks do: the Global / Objects switch, a row of the object list (an object, a
//    part, a height range) and a page tab of the strip. No settings change.
//  - project_get_settings / project_set_settings reach wipe_tower_x / wipe_tower_y (per-plate prime tower
//    position; a move is what a drag of the tower does) and the project-config flush / filament-map keys
//    (mcp gaps PR-09: flush_volumes_matrix, flush_multiplier, filament_map*). With `plate`, filament_map and
//    filament_map_mode are that plate's own (mcp gaps 13; agent test mode only).
//  - curr_bed_type, the plate type (mcp gaps 19): the project's through the sidebar's Bed type list, a plate's own as
//    its Plate Settings dialog sets it (agent test mode only). It goes in a call of its own.
//  - filament_colour, a filament slot's own colour (agent test mode only): what the slot's colour swatch in the sidebar
//    does once its dialog is closed with OK. It goes in a call of its own.
//
// The rules that need no window (page names, the plate keys) are in McpReach.hpp.

#include "slic3r/GUI/Mcp/McpReach.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/FilamentColorUtils.hpp"
#include "slic3r/GUI/FilamentColourPicker.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/ObjectDataViewModel.hpp"
#include "slic3r/GUI/ParamsDialog.hpp"
#include "slic3r/GUI/ParamsPanel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/Widgets/ComboBox.hpp"
#include "slic3r/GUI/Widgets/TabCtrl.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/FilamentColorLibrary.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/PlateBedTypes.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/SettingsFolds.hpp"
#include "libslic3r/SettingsView.hpp"

#include <wx/button.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// The settings tabs the Process panel shows one of, by the name the commands use.
struct PanelTab
{
    const char* name;
    Tab*        tab;
};

std::vector<PanelTab> panel_tabs()
{
    GUI_App&              app = wxGetApp();
    std::vector<PanelTab> out{{"process", app.get_tab(Preset::TYPE_PRINT)}};
    if (app.model_tabs_list.size() >= 3) {
        out.push_back({"object", app.get_model_tab(false)});
        out.push_back({"part", app.get_model_tab(true)});
        out.push_back({"height_range", app.get_layer_tab()});
    }
    out.push_back({"plate", app.get_plate_tab()});
    return out;
}

ParamsPanel& ui_params_panel()
{
    ui_plater();
    ParamsPanel* panel = wxGetApp().params_panel();
    if (panel == nullptr)
        fail("not_ready", "The Process panel is not up yet");
    return *panel;
}

// The tab the Process panel shows, or nullptr when it shows none (Objects with nothing selected).
const PanelTab* shown_tab(const std::vector<PanelTab>& tabs)
{
    ParamsPanel& panel = ui_params_panel();
    if (!panel.IsShown())
        return nullptr;
    for (const PanelTab& t : tabs)
        if (t.tab != nullptr && t.tab->IsShown() && (panel.is_object_mode() ? std::string(t.name) != "process" : std::string(t.name) == "process"))
            return &t;
    return nullptr;
}

// The pages a tab's page list shows (TabCtrl), in its order, with each page's own title.
std::vector<PageName> strip_pages(Tab& tab)
{
    std::vector<PageName> out;
    TabCtrl*              strip = tab.page_strip();
    if (strip == nullptr)
        return out;
    for (unsigned int i = 0; i < strip->GetCount(); ++i) {
        const wxString label = strip->GetItemText(i);
        PageName       page{std::string(label.ToUTF8().data()), std::string(label.ToUTF8().data())};
        for (const auto& p : tab.get_pages())
            if (p->get_show() && Tab::translate_category(p->title(), tab.type()) == label) {
                page.title = std::string(p->title().ToUTF8().data());
                break;
            }
        out.push_back(std::move(page));
    }
    return out;
}

json tab_json(const PanelTab& t, bool shown)
{
    json out{{"type", t.name}, {"shown", shown}};
    if (auto* model = dynamic_cast<TabPrintModel*>(t.tab))
        out["has_target"] = model->has_model_config();
    json                        pages    = json::array();
    const std::vector<PageName> names    = strip_pages(*t.tab);
    const int                   selected = t.tab->page_strip() != nullptr ? t.tab->page_strip()->GetSelection() : -1;
    for (size_t i = 0; i < names.size(); ++i)
        pages.push_back({{"index", i}, {"title", names[i].title}, {"label", names[i].label}, {"changed", t.tab->page_strip()->GetItemChanges((unsigned int) i)}});
    // The user hid these in the Custom settings view: the list on screen has no tab for them.
    for (const Page* page : t.tab->pages_hidden_by_user())
        pages.push_back({{"title", into_u8(page->title())}, {"label", into_u8(Tab::translate_category(page->title(), t.tab->type()))}, {"hidden", true}});
    out["pages"]    = std::move(pages);
    out["selected"] = selected >= 0 && selected < int(names.size()) ? json(names[size_t(selected)].title) : json(nullptr);
    return out;
}

json panel_json(const std::string& only)
{
    ParamsPanel&                panel = ui_params_panel();
    const std::vector<PanelTab> tabs  = panel_tabs();
    const PanelTab*             shown = shown_tab(tabs);
    json                        list  = json::array();
    for (const PanelTab& t : tabs)
        if (t.tab != nullptr && (only.empty() || only == t.name))
            list.push_back(tab_json(t, &t == shown));
    json out{{"region", panel.is_object_mode() ? "objects" : "global"}, {"shown", shown != nullptr ? json(shown->name) : json(nullptr)}, {"tabs", std::move(list)}};
    if (shown != nullptr && shown->tab->page_strip() != nullptr) {
        const int                   sel   = shown->tab->page_strip()->GetSelection();
        const std::vector<PageName> names = strip_pages(*shown->tab);
        out["page"]                       = sel >= 0 && sel < int(names.size()) ? json(names[size_t(sel)].title) : json(nullptr);
    }
    return out;
}

// The settings tab whose sections `where` means: the Process panel's (""), or the one in the open Filament or Printer
// settings window. With the page it shows.
std::pair<Tab*, const Page*> sections_page(const std::string& where)
{
    Tab* tab = nullptr;
    if (where.empty() || where == "process") {
        const std::vector<PanelTab> tabs  = panel_tabs();
        const PanelTab*             shown = shown_tab(tabs);
        if (shown == nullptr)
            fail("not_shown", "The Process panel shows no settings tab: settings_page_select picks one");
        tab = shown->tab;
    } else {
        ParamsDialog* dialog = wxGetApp().params_dialog();
        tab                  = dialog != nullptr && dialog->IsShown() ? dynamic_cast<Tab*>(dialog->panel()->get_current_tab()) : nullptr;
        if (tab == nullptr || (tab->fold_kind() == SettingsFoldKind::Printer) != (where == "printer"))
            fail("not_shown", "The " + where + " settings window is not open: widget_click opens it from the sidebar");
    }
    TabCtrl*  strip = tab->page_strip();
    const int item  = strip != nullptr ? strip->GetSelection() : -1;
    if (item >= 0)
        for (const auto& page : tab->get_pages())
            if (tab->page_shown(*page) && Tab::translate_category(page->title(), tab->type()) == strip->GetItemText((unsigned int) item))
                return {tab, page.get()};
    fail("not_shown", "No settings page is shown");
}

json sections_json(const std::string& where)
{
    const auto [tab, page] = sections_page(where);
    json list              = json::array();
    for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
        const bool shown = group->stb != nullptr && !group->title.empty() ? group->stb->IsShown() : group->sizer != nullptr;
        list.push_back({{"title", into_u8(group->title)}, {"label", group->title.empty() ? std::string() : into_u8(_(group->title))},
                        {"can_fold", bool(group->m_is_folded)}, {"expanded", !group->is_folded()}, {"shown", shown},
                        {"changed", tab->changed_settings_count(*group)}});
    }
    return {{"page", into_u8(page->title())}, {"groups", std::move(list)}};
}

// The page of `tab` that holds a setting, or nullptr.
const Page* page_of_setting(Tab& tab, const std::string& key)
{
    for (const auto& page : tab.get_pages())
        for (const ConfigOptionsGroupShp& group : page->m_optgroups)
            for (const Line& line : group->get_lines())
                for (const std::string& id : line_option_ids(line))
                    if (id == key || SettingsViewKeys::base_key(id) == key)
                        return page.get();
    return nullptr;
}

// What settings_page_select selects in the object list, read off the call.
struct RowArgs
{
    bool   object = false, part = false, range = false;
    int    object_index = -1, part_index = -1;
    double min_z = 0, max_z = 0;
};

void select_row(Plater& plater, const RowArgs& row)
{
    Model&      model = plater.model();
    ObjectList* list  = wxGetApp().obj_list();
    if (list == nullptr)
        fail("not_ready", "The object list is not up yet");
    if (row.object_index < 0 || row.object_index >= int(model.objects.size()))
        fail("no_such_object", "No object " + std::to_string(row.object_index) + ": the project has " + std::to_string(model.objects.size()));
    ModelObject* object = model.objects[size_t(row.object_index)];
    if (row.part) {
        if (row.part_index < 0 || row.part_index >= int(object->volumes.size()))
            fail("no_such_part", "No part " + std::to_string(row.part_index) + ": object " + std::to_string(row.object_index) + " has " +
                                     std::to_string(object->volumes.size()));
        if (object->volumes.size() < 2)
            fail("no_such_part", "Object " + std::to_string(row.object_index) + " has one part, which the object list shows as the object itself");
        list->select_items(std::vector<ObjectVolumeID>{{object, object->volumes[size_t(row.part_index)]}});
        return;
    }
    if (row.range) {
        constexpr double eps = 1e-4;
        for (const auto& entry : object->layer_config_ranges)
            if (std::abs(entry.first.first - row.min_z) < eps && std::abs(entry.first.second - row.max_z) < eps) {
                const wxDataViewItem item = list->GetModel()->GetItemByLayerRange(row.object_index, entry.first);
                if (!item.IsOk())
                    fail("not_shown", "The object list shows no row for that height range");
                wxDataViewItemArray items;
                items.Add(item);
                list->select_items(items);
                list->selection_changed();
                return;
            }
        fail("no_such_range", "Object " + std::to_string(row.object_index) + " has no height range from " + std::to_string(row.min_z) + " to " +
                                  std::to_string(row.max_z) + " mm (settings_get target object lists them)");
    }
    list->select_items(std::vector<ObjectVolumeID>{{object, nullptr}});
}

std::vector<double> tower_values(const DynamicPrintConfig& project, const std::string& key)
{
    if (const auto* option = project.option<ConfigOptionFloats>(key))
        return option->values;
    return {};
}

double tower_at(const DynamicPrintConfig& project, const std::string& key, int plate)
{
    const auto* option = project.option<ConfigOptionFloats>(key);
    return option != nullptr && !option->values.empty() ? option->get_at(size_t(plate)) : 0.0;
}

int plate_or_current(const json& args, PartPlateList& plates)
{
    const int plate = arg_int(args, "plate", plates.get_curr_plate_index());
    if (plate < 0 || plate >= plates.get_plate_count())
        fail("no_such_plate", "No plate " + std::to_string(plate) + ": the project has " + std::to_string(plates.get_plate_count()));
    return plate;
}

PresetBundle& project_bundle()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        fail("not_ready", "The presets are not loaded yet");
    return *bundle;
}

// The plate's own filament map and mode, as project_get_settings / project_set_settings report them.
json plate_map_json(PartPlate& plate)
{
    const std::vector<int> own = plate.get_manual_filament_map();
    if (own.empty())
        return {{"filament_map_mode", "Auto For Flush"}, {"filament_map", nullptr}};
    return {{"filament_map_mode", "Manual"}, {"filament_map", own}};
}

// Default keys for project_get_settings when the caller omits `keys`.
std::vector<std::string> default_project_keys()
{
    std::vector<std::string> keys = plate_position_keys();
    for (const std::string& key : project_config_keys())
        keys.push_back(key);
    keys.push_back("curr_bed_type");
    keys.push_back("filament_colour");
    return keys;
}

// A filament slot's colours as project_get_settings and project_set_settings report them.
json filament_colour_json(const DynamicPrintConfig& project, std::size_t slot)
{
    const auto*         swatches = project.option<ConfigOptionStrings>("filament_colour");
    const std::string   swatch   = swatches != nullptr && slot < swatches->values.size() ? swatches->values[slot] : std::string();
    const FilamentColor colour   = FilamentColorUtils::GetFilamentColorFromConfig(&project, slot, swatch); // no list of its own: the one colour
    const std::string   split    = FilamentColorUtils::GetColourMakeUp(&project, slot).split;
    return {{"slot", slot}, {"colour", swatch}, {"colours", colour.colors}, {"gradient", colour.IsGradient()}, {"split", split.empty() ? json(nullptr) : json(split)}};
}

// project_set_settings with filament_colour: the slot's swatch (PlaterPresetComboBox::ChangeExtruderColor), from its dialog's OK on.
json set_filament_colour(const FilamentColourRequest& wanted)
{
    Plater& plater = ui_plater();
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: wait for it (app_wait) first");
    const std::vector<PlaterPresetComboBox*>& lists = plater.sidebar().combos_filament();
    if (wanted.slot >= int(lists.size()) || lists[std::size_t(wanted.slot)] == nullptr)
        throw ToolFailure("No filament slot " + std::to_string(wanted.slot) + ": the project has " + std::to_string(lists.size()) + ", counted from 0",
                          {{"code", "no_such_slot"}, {"slots", lists.size()}});
    PlaterPresetComboBox& list = *lists[std::size_t(wanted.slot)];
    if (list.clr_picker == nullptr || !list.clr_picker->IsEnabled())
        fail("disabled", "That slot's colour swatch is disabled");

    const std::size_t   slot   = std::size_t(wanted.slot);
    const FilamentColor colour = FilamentColor::FromColors(wanted.colours, wanted.gradient ? FilamentColorMode::Gradient : FilamentColorMode::Segment);
    const json          before = filament_colour_json(project_bundle().project_config, slot);
    // As the dialog leaves it for newly picked colours: equal parts; the slot's rotation, twist and glow stay.
    FilamentColorUtils::ColourMakeUp make_up = FilamentColorUtils::GetColourMakeUp(&project_bundle().project_config, slot);
    make_up.split.clear();
    const json requested{{"slot", slot}, {"colour", colour.PrimaryColor()}, {"colours", colour.colors}, {"gradient", colour.IsGradient()}, {"split", nullptr}};
    const bool changes = before != requested;
    if (changes) {
        RememberFilamentColours(colour.colors); // the dialog's recent colours
        list.ApplyFilamentColor(colour, &make_up);
    }
    const DynamicPrintConfig& now = project_bundle().project_config;
    return {{"requested", {{"filament_colour", requested}}},
            {"values", {{"filament_colour", now.option("filament_colour") != nullptr ? json(now.opt_serialize("filament_colour")) : json(nullptr)}}},
            {"before", before},
            {"now", filament_colour_json(now, slot)},
            {"changed", changes},
            {"recalculates_flush_volumes", changes && wxGetApp().app_config->get("auto_calculate") == "true"}};
}

// The plate types the sidebar's Bed type list offers, by its rows; none when the printer has one type (the list is grey).
std::vector<int> project_bed_types(Plater& plater)
{
    std::vector<int> out;
    ComboBox*        list = plater.sidebar().get_bed_type_combox();
    if (list == nullptr || !list->IsEnabled())
        return out;
    const t_config_enum_values& known = ConfigOptionEnum<BedType>::get_enum_values();
    for (const std::string& name : plater.sidebar().get_bed_type_combo_enum_values()) {
        const auto it = known.find(name);
        out.push_back(it != known.end() ? it->second : int(btDefault));
    }
    return out;
}

// The types a plate's Plate Settings offers beside "as the project"; none when the choice is grey there.
std::vector<int> plate_bed_types()
{
    std::vector<int>             out;
    PresetBundle&                bundle  = project_bundle();
    const PlateBedTypes::Allowed allowed = PlateBedTypes::allowed_bed_types(bundle.printers.get_edited_preset().config, bundle.is_bbl_vendor());
    if (!PlateBedTypes::supports_bed_type_choice(allowed))
        return out;
    for (int type = int(btDefault) + 1; type < int(btCount); ++type)
        if (PlateBedTypes::is_allowed(allowed, BedType(type)))
            out.push_back(type);
    return out;
}

int project_bed_type()
{
    const auto* option = project_bundle().project_config.option("curr_bed_type");
    return option != nullptr ? option->getInt() : int(btDefault);
}

json bed_type_names(const std::vector<int>& types)
{
    json out = json::array();
    for (const int type : types)
        out.push_back(bed_type_key_name(type));
    return out;
}

// The plate types as project_get_settings and project_set_settings report them.
json bed_type_json(Plater& plater, int plate)
{
    const PartPlate& p   = *plater.get_partplate_list().get_plate(plate);
    const BedType    own = p.get_bed_type(false);
    return {{"project", bed_type_key_name(project_bed_type())},
            {"plate_own", own == btDefault ? json(nullptr) : json(bed_type_key_name(own))},
            {"plate_uses", bed_type_key_name(p.get_bed_type(true))},
            {"project_choices", bed_type_names(project_bed_types(plater))},
            {"plate_choices", bed_type_names(plate_bed_types())}};
}

// project_set_settings with curr_bed_type.
json set_bed_type(const json& args, const std::optional<std::string>& wanted)
{
    Plater&        plater    = ui_plater();
    PartPlateList& plates    = plater.get_partplate_list();
    const bool     for_plate = args.contains("plate");
    const int      plate     = plate_or_current(args, plates);
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: wait for it (app_wait) first");
    const std::vector<int> offered = for_plate ? plate_bed_types() : project_bed_types(plater);
    const BedTypeRequest   request = resolve_bed_type(wanted, for_plate, offered);
    if (!request.code.empty())
        throw ToolFailure(request.why, {{"code", request.code}, {"key", "curr_bed_type"}});

    bool changed = false;
    json out     = json::object();
    if (for_plate) {
        PartPlate*    target = plates.get_plate(plate);
        const BedType own    = target->get_bed_type(false);
        // The dialog compares with the type in use: the project's own, chosen for a plate that follows it, changes nothing.
        if (target->get_bed_type(true) != BedType(request.type) && own != BedType(request.type)) {
            plater.select_view_3D("3D");
            if (plates.get_curr_plate_index() != plate && plater.select_plate(plate) != 0)
                fail("not_ready", "Could not select plate " + std::to_string(plate));
            if (!plater.set_current_plate_bed_type_for_agent(BedType(request.type)))
                fail("not_ready", "The plate did not take the plate type");
            changed = plates.get_plate(plate)->get_bed_type(false) != own;
        } else if (own != BedType(request.type))
            out["note"] = "The plate uses that type already, as the project's; Plate Settings then gives it none of its own";
    } else if (project_bed_type() != request.type) {
        const auto row = std::find(offered.begin(), offered.end(), request.type);
        pick_row(plater.sidebar().get_bed_type_combox(), int(row - offered.begin()));
        if (project_bed_type() != request.type)
            fail("not_ready", "The project did not take the plate type");
        changed = true;
    }
    out["requested"] = {{"curr_bed_type", wanted ? json(*wanted) : json(nullptr)}};
    out["bed_type"]  = bed_type_json(ui_plater(), plate);
    out["values"]    = {{"curr_bed_type", out["bed_type"][for_plate ? "plate_own" : "project"]}};
    out["changed"]   = changed;
    out["level"]     = for_plate ? "plate" : "project";
    out["plate"]     = plate;
    return out;
}

// A JSON value as the text a project_settings.config file would hold for the setting.
std::string project_setting_text(const std::string& key, const json& value)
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
            out += (out.empty() ? "" : ",") + project_setting_text(key, item);
        }
        return out;
    }
    fail("invalid_value", key + ": give the value as text, a number, a boolean or a list of those");
}

// A parsed project option's numbers, for check_project_config_value: a float list, an int list or one float. An
// enum (filament_map_mode) has none to check beyond its parse.
std::vector<double> option_numbers(const ConfigOption* opt)
{
    if (const auto* floats = dynamic_cast<const ConfigOptionFloats*>(opt))
        return floats->values;
    if (const auto* ints = dynamic_cast<const ConfigOptionInts*>(opt))
        return std::vector<double>(ints->values.begin(), ints->values.end());
    if (const auto* one = dynamic_cast<const ConfigOptionFloat*>(opt))
        return {one->value};
    return {};
}

} // namespace

void register_reach_tools(CommandCatalog& catalog)
{
    const json tab_prop = enum_prop({"process", "object", "part", "height_range", "plate"}, "Only this settings tab.");

    NativeCommand pages = inspect_tool(
        "settings_list_pages", L("List settings pages"),
        "The Process panel of the sidebar: `region` (global, the process preset; objects, the settings of what the object "
        "list has selected), `shown` (the settings tab on screen: process, object, part, height_range or plate; null when "
        "Objects has nothing selected), `page` (the page picked in its page list) and `tabs`: each tab's list of pages "
        "(index, `title` as settings_page_select takes it, `label` as its tab shows it, `changed`: how many of its settings are changed, "
        "the orange number on its tab: from the saved preset for the process, an own value for an object, part, height range or plate), the page picked, whether it is "
        "shown, pages the user hid in the Custom settings view (`hidden`, no index) and, for the object tabs, `has_target` (it holds an object's, part's or range's settings). It only reads; "
        "widget_list then reads the rows of the page on screen.",
        object_schema({{"type", tab_prop}}),
        [](const json& args, ToolContext& ctx) {
            const std::string only = arg_string(args, "type");
            return ToolResult::ok(ctx.run_ui([only] { return panel_json(only); }));
        });
    pages.group = "Presets";
    catalog.add(pages);

    NativeCommand select = change_tool(
        "settings_page_select", L("Show a settings page"), "Presets",
        "Show a page of the Process panel, as clicks do: `region` turns its Global / Objects switch; `object` (index in "
        "object_list) selects that object's row in the object list, with `part` (its index in the object; an object of "
        "one part has no part rows) a part's or modifier's row, or with `min_z` and `max_z` a height range's row; "
        "`page` then picks a page of the page list by its title or label, any case (Quality, Strength, Speed, Support, "
        "Multimaterial, Others, Filament, ...); `setting` instead goes to a setting by its key, as a search result does: its page opens, "
        "a folded group that holds it opens for this visit, and its field takes the focus. An object row turns the switch to Objects unless `region` says otherwise. Nothing "
        "changes a setting. A page hidden in the Custom settings view opens as a search result does: its settings show until the view changes (`opened_hidden`). The page draws a moment later: read it with settings_list_pages and widget_list. Refused: "
        "no_such_page (the reply lists the pages), not_shown (Objects with nothing selected has no page to pick). The "
        "sidebar shows on Prepare and Preview; from another tab this shows Prepare.",
        object_schema({{"region", enum_prop({"global", "objects"}, "The Global / Objects switch.")},
                       {"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Select this object's row (index in object_list)."}}},
                       {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "With object: select this part's row (index in the object)."}}},
                       {"min_z", {{"type", "number"}, {"minimum", 0}, {"description", "With object and max_z: select this height range's row."}}},
                       {"max_z", {{"type", "number"}, {"minimum", 0}, {"description", "With object and min_z: the range's top, mm."}}},
                       {"page", prop("string", "The page to pick, by title or label.")},
                       {"setting", prop("string", "Instead of page: the key of the setting to go to, for example seam_position.")}}),
        [](const json& args, ToolContext& ctx) {
            RowArgs row;
            row.object       = args.is_object() && args.contains("object");
            row.part         = args.is_object() && args.contains("part");
            row.range        = args.is_object() && (args.contains("min_z") || args.contains("max_z"));
            row.object_index = arg_int(args, "object", -1);
            row.part_index   = arg_int(args, "part", -1);
            row.min_z        = arg_double(args, "min_z", 0);
            row.max_z        = arg_double(args, "max_z", 0);
            const std::string region = arg_string(args, "region");
            const std::string page   = arg_string(args, "page");
            const bool        paged  = args.is_object() && args.contains("page");
            const std::string setting = arg_string(args, "setting");
            const bool        jump    = args.is_object() && args.contains("setting");
            if (!row.object && !paged && !jump && region.empty())
                fail("invalid_argument", "Give region, object, page or setting");
            if (paged && jump)
                fail("invalid_argument", "Give page or setting, not both");
            if (jump && setting.empty())
                fail("invalid_argument", "setting names a setting");
            if ((row.part || row.range) && !row.object)
                fail("invalid_argument", "part, min_z and max_z go with object");
            if (row.part && row.range)
                fail("invalid_argument", "Give part or a height range, not both");
            if (row.range && !(args.contains("min_z") && args.contains("max_z")))
                fail("invalid_argument", "A height range needs min_z and max_z");
            if (paged && page.empty())
                fail("invalid_argument", "page names a page");
            // The switch and the row first: the panel swaps its tab in its own events, so the page is picked in a later call.
            ctx.run_ui([row, region] {
                Plater& plater = ui_plater();
                ParamsPanel& panel = ui_params_panel();
                if (MainFrame* frame = wxGetApp().mainframe; frame != nullptr && frame->m_tabpanel != nullptr) {
                    const int sel = frame->m_tabpanel->GetSelection();
                    if (sel != MainFrame::tp3DEditor && sel != MainFrame::tpPreview)
                        frame->select_tab(MainFrame::tp3DEditor);
                }
                plater.reveal_sidebar_section(SidebarSections::Section::Process);
                if (row.object)
                    select_row(plater, row);
                if (region == "global")
                    panel.switch_to_global();
                else if (region == "objects" || row.object)
                    panel.switch_to_object(false);
                return json();
            });
            if (jump)
                return ToolResult::ok(ctx.run_ui([setting] {
                    const std::vector<PanelTab> tabs  = panel_tabs();
                    const PanelTab*             shown = shown_tab(tabs);
                    if (shown == nullptr)
                        fail("not_shown", "The Process panel shows no settings tab: select an object (object) or switch to region global");
                    if (page_of_setting(*shown->tab, setting) == nullptr)
                        fail("no_such_setting", "No page of the " + std::string(shown->name) + " tab has the setting \"" + setting + "\"");
                    shown->tab->activate_option(setting, wxEmptyString);
                    json reply       = panel_json("");
                    reply["setting"] = setting;
                    return reply;
                }));
            bool opened = false;
            if (paged)
                opened = ctx.run_ui([page]() -> json {
                    const std::vector<PanelTab> tabs  = panel_tabs();
                    const PanelTab*             shown = shown_tab(tabs);
                    if (shown == nullptr || match_settings_page(strip_pages(*shown->tab), page) >= 0)
                        return false;
                    const std::vector<const Page*> hidden = shown->tab->pages_hidden_by_user();
                    std::vector<PageName>          names;
                    for (const Page* p : hidden)
                        names.push_back({into_u8(p->title()), into_u8(Tab::translate_category(p->title(), shown->tab->type()))});
                    const int index = match_settings_page(names, page);
                    if (index >= 0)
                        shown->tab->reveal_hidden_settings(*hidden[size_t(index)]);
                    return index >= 0;
                }).get<bool>();
            return ToolResult::ok(ctx.run_ui([page, paged, opened] {
                json reply = panel_json("");
                if (!paged)
                    return reply;
                const std::vector<PanelTab> tabs  = panel_tabs();
                const PanelTab*             shown = shown_tab(tabs);
                if (shown == nullptr || shown->tab->page_strip() == nullptr)
                    fail("not_shown", "The Process panel shows no settings tab: select an object (object) or switch to region global");
                const std::vector<PageName> names = strip_pages(*shown->tab);
                const int                   index = match_settings_page(names, page);
                if (index < 0) {
                    json titles = json::array();
                    for (const PageName& n : names)
                        titles.push_back(n.title);
                    throw ToolFailure("The " + std::string(shown->name) + " tab has no page \"" + page + "\"",
                                      {{"code", "no_such_page"}, {"tab", shown->name}, {"pages", std::move(titles)}});
                }
                shown->tab->page_strip()->SelectItem(index);
                reply              = panel_json("");
                reply["requested"] = names[size_t(index)].title;
                if (opened)
                    reply["opened_hidden"] = true;
                return reply;
            }));
        });
    catalog.add(select);

    const json where_prop = enum_prop({"process", "filament", "printer"}, "process (default): the Process panel, whatever tab it shows; filament or printer: that settings window, which has to be open.");

    NativeCommand groups = inspect_tool(
        "settings_groups", L("List the groups of a settings page"),
        "The groups of the settings page on screen (Layer height, Seam, Precision, ...), top to bottom: `title` (English, as "
        "settings_group_fold takes it), `label` (as shown), `expanded` (false: folded to its title, its rows are not on screen), "
        "`can_fold` (a group without a title cannot), `shown` (false: the settings view hides it) and `changed`, how many of its "
        "settings are changed, which a folded title shows. It only reads.",
        object_schema({{"where", where_prop}}),
        [](const json& args, ToolContext& ctx) {
            const std::string where = arg_string(args, "where");
            return ToolResult::ok(ctx.run_ui([where] { return sections_json(where); }));
        });
    groups.group = "Presets";
    catalog.add(groups);

    catalog.add(change_tool(
        "settings_group_fold", L("Fold or unfold settings groups"), "Presets",
        "Fold a group of the settings page on screen to its title or open it again (`expanded`), as a click on the title does: `group` by "
        "its title or label, any case, or without it every group the page shows. It is remembered for all presets and printers, and "
        "the object, part, height range and plate tabs share it with the process. No setting changes, and settings_get / settings_set work on a "
        "folded group as before. The reply is settings_groups'.",
        object_schema({{"expanded", {{"type", "boolean"}, {"description", "true opens, false folds."}}},
                       {"group", prop("string", "The group, by title or label; default every group the page shows.")},
                       {"where", where_prop}},
                      {"expanded"}),
        [](const json& args, ToolContext& ctx) {
            const std::string where    = arg_string(args, "where");
            const std::string group    = arg_string(args, "group");
            const bool        one      = args.contains("group");
            const bool        expanded = arg_bool(args, "expanded", true);
            return ToolResult::ok(ctx.run_ui([where, group, one, expanded] {
                const auto [tab, page] = sections_page(where);
                std::vector<PageName>    names;
                std::vector<std::string> keys;
                for (const ConfigOptionsGroupShp& g : page->m_optgroups)
                    if (g->m_is_folded) {
                        names.push_back({into_u8(g->title), into_u8(_(g->title))});
                        keys.push_back(g->view_key);
                    }
                std::string clicked;
                if (one) {
                    const int index = match_settings_page(names, group);
                    if (index < 0) {
                        json titles = json::array();
                        for (const PageName& n : names)
                            titles.push_back(n.title);
                        throw ToolFailure("The page has no group \"" + group + "\" that folds", {{"code", "no_such_group"}, {"groups", std::move(titles)}});
                    }
                    clicked = keys[size_t(index)];
                    keys    = {clicked};
                } else
                    keys = tab->foldable_sections(*page);
                const std::string page_key = page->view_key; // the page may be built again meanwhile
                tab->fold_sections(page_key, keys, !expanded, clicked);
                return sections_json(where);
            }));
        }));

    const json plate_prop = {{"type", "integer"}, {"minimum", 0}, {"description", "Plate index from plate_list; default the current plate."}};

    NativeCommand get = inspect_tool(
        "project_get_settings", L("Read the project's settings"),
        "Read the project's own settings from its project_config (what a saved 3MF's project_settings.config holds):\n"
        "- Per-plate prime tower: wipe_tower_x / wipe_tower_y (mm from the plate's front left corner). `values` holds "
        "the current plate's, `per_plate` every plate's.\n"
        "- Project-wide flush / filament map: flush_volumes_matrix, flush_multiplier, filament_map, filament_map_2, "
        "filament_volume_map, filament_nozzle_map, filament_map_mode. Values are text in the form a project file has "
        "them (a matrix or map is a comma-separated list).\n"
        "- curr_bed_type: the plate type (\"Textured PEI Plate\") the sidebar's Bed type shows. `bed_type` has it as `project`, "
        "`plate_own` (the type `plate` has of its own; null: it follows the project), `plate_uses`, and the types to choose from for each "
        "(`project_choices`, `plate_choices`; empty when the printer has one type).\n"
        "- filament_colour: the colour each filament slot's swatch shows (of several, the first). `filament_colours` has every slot's "
        "`slot` (from 0), `colour`, `colours`, `gradient` and `split` (the parts' percentages, null for equal ones).\n"
        "`plate_filament_map`: the filament_map and filament_map_mode of `plate` itself; Manual with a map wins over the "
        "project's, Auto For Flush (map null) means it has none of its own.\n"
        "`keys` limits them; without it every key above is returned. A key that is not one of these goes to `unknown`.",
        object_schema({{"plate", plate_prop},
                       {"keys",
                        {{"type", "array"},
                         {"items", {{"type", "string"}}},
                         {"maxItems", 30},
                         {"description", "Project keys to read; default every key above."}}}}),
        [](const json& args, ToolContext& ctx) {
            std::vector<std::string> keys;
            if (args.is_object() && args.contains("keys"))
                for (const json& key : args["keys"])
                    keys.push_back(key.is_string() ? key.get<std::string>() : std::string());
            else
                keys = default_project_keys();
            return ToolResult::ok(ctx.run_ui([args, keys] {
                Plater&                   plater  = ui_plater();
                const int                 plate   = plate_or_current(args, plater.get_partplate_list());
                const DynamicPrintConfig& project = project_bundle().project_config;
                json                      values = json::object(), per_plate = json::object(), unknown = json::array(), bed_type, colours;
                for (const std::string& key : keys) {
                    if (is_plate_position_key(key)) {
                        values[key]    = tower_at(project, key, plate);
                        per_plate[key] = tower_values(project, key);
                    } else if (is_project_config_key(key)) {
                        if (project.option(key) == nullptr)
                            values[key] = nullptr;
                        else
                            values[key] = project.opt_serialize(key);
                    } else if (is_bed_type_key(key)) {
                        values[key] = bed_type_key_name(project_bed_type());
                        bed_type    = bed_type_json(plater, plate);
                    } else if (is_filament_colour_key(key)) {
                        values[key] = project.option(key) != nullptr ? json(project.opt_serialize(key)) : json(nullptr);
                        colours     = json::array();
                        for (std::size_t slot = 0; slot < plater.sidebar().combos_filament().size(); ++slot)
                            colours.push_back(filament_colour_json(project, slot));
                    } else {
                        unknown.push_back(key);
                    }
                }
                json out{{"plate", plate}, {"values", std::move(values)}};
                if (std::any_of(keys.begin(), keys.end(), [](const std::string& key) { return is_plate_map_key(key); }))
                    out["plate_filament_map"] = plate_map_json(*plater.get_partplate_list().get_plate(plate));
                if (!bed_type.is_null())
                    out["bed_type"] = std::move(bed_type);
                if (!colours.is_null())
                    out["filament_colours"] = std::move(colours);
                if (!per_plate.empty())
                    out["per_plate"] = std::move(per_plate);
                if (!unknown.empty())
                    out["unknown"] = std::move(unknown);
                return out;
            }));
        });
    get.group = "Project";
    catalog.add(get);

    NativeCommand set = change_tool(
        "project_set_settings", L("Change the project's settings"), "Project",
        "Change the project's own settings (one undo step). `values` may mix:\n"
        "- wipe_tower_x / wipe_tower_y: mm from the plate's front left corner (a number for `plate`, default the "
        "current plate, or {index, value} for another plate). Selects that plate, shows Prepare, stores the position "
        "and redraws; the 3D view keeps the tower on the plate, so a position past the edge is moved back (`moved`).\n"
        "- flush_volumes_matrix, flush_multiplier, filament_map, filament_map_2, filament_volume_map, "
        "filament_nozzle_map, filament_map_mode: text as a project file holds them, or a number / list. Written into "
        "project_config (same place as Flushing volumes / filament map UI). Checked first, refused with invalid_value: "
        "the matrix is filaments x filaments values (or one such block per extruder), each 0..20000 mm3, the "
        "diagonal (a filament into itself) at most 0.5; flush_multiplier 0..3; filament_map an extruder 1..n per filament; the other maps a whole number "
        "0..64 per filament (a map may be shorter than the filament list, as the app's own often is). A plate with its own (manual) filament map keeps it: after filament_map the reply lists "
        "them in `plates_with_own_filament_map`.\n"
        "- With `plate`, filament_map and filament_map_mode are that plate's own, not the project's: a map (one extruder "
        "per filament; the mode becomes Manual), or mode \"Auto For Flush\" to take it away again. Manual without a map keeps "
        "the plate's, and is refused when it has none. `level` in the reply says plate or project. The next slice asks "
        "about a changed arrangement (plate_slice no_dialog does not).\n"
        "- curr_bed_type, alone in its call: the plate type by its name in a project file (project_get_settings lists the choices). "
        "Without `plate` it is picked in the sidebar's Bed type list, as a person does: the project's, "
        "and no undo step, as in the app. With `plate` that plate is selected and gets a type of its own, as its Plate Settings does (one "
        "undo step); null or \"Default Plate\" makes it follow the project again. Refused with one_bed_type on a printer without a choice.\n"
        "- filament_colour, alone in its call and in agent test mode only: the colour of one filament slot, as its colour swatch in the "
        "sidebar sets it: {slot, colours, gradient}. `slot` counts from 0; `colours` is one \"#RRGGBB\" or up to 4, side by side in equal "
        "parts; with `gradient` true 2 to 5 that follow each other along the filament. No undo step, as in the app, and a slice made earlier is dropped. "
        "`recalculates_flush_volumes` true: the app's automatic calculation is on and writes new flush volumes right after the "
        "reply (project_get_settings reads them). Refused with no_such_slot. A colour of a filament's own list, unequal parts, rotation and glow are "
        "set in the dialog the swatch opens (widget_click).\n"
        "All values are checked before any is applied: a refusal, or values that are there already (`changed` false), "
        "takes no undo step. Refused: "
        "unknown_key (another key; presets' settings change with settings_set), invalid_value, locked (a locked plate "
        "when moving the tower), slicing. A slice made earlier is no longer current.",
        object_schema({{"plate", plate_prop},
                       {"values",
                        {{"type", "object"},
                         {"minProperties", 1},
                         {"maxProperties", 20},
                         {"description", "wipe_tower_x/y (mm or {index,value}) and/or flush/filament-map project keys; or curr_bed_type alone; or filament_colour alone."}}}},
                      {"values"}),
        [](const json& args, ToolContext& ctx) {
            const json values = args.at("values");
            if (!values.is_object() || values.empty())
                fail("invalid_argument", "values maps project setting names to values");
            if (values.contains("curr_bed_type")) {
                const json& type = values["curr_bed_type"];
                if (values.size() != 1)
                    fail("invalid_argument", "curr_bed_type goes in a call of its own");
                if (!type.is_string() && !type.is_null())
                    throw ToolFailure("curr_bed_type takes the name of a plate type", {{"code", "invalid_value"}, {"key", "curr_bed_type"}});
                if (args.contains("plate") && !AgentTestMode::enabled())
                    fail("not_test_mode", "A plate's own plate type is set in agent test mode only");
                const std::optional<std::string> wanted = type.is_string() ? std::optional<std::string>(type.get<std::string>()) : std::nullopt;
                return ToolResult::ok(ctx.run_ui([args, wanted] { return set_bed_type(args, wanted); }));
            }
            if (values.contains("filament_colour")) {
                if (values.size() != 1)
                    fail("invalid_argument", "filament_colour goes in a call of its own");
                if (args.contains("plate"))
                    fail("invalid_argument", "A filament slot has one colour on every plate: leave plate out");
                const FilamentColourRequest wanted = parse_filament_colour(values["filament_colour"]);
                if (!wanted.why.empty())
                    throw ToolFailure(wanted.why, {{"code", "invalid_value"}, {"key", "filament_colour"}});
                if (!AgentTestMode::enabled())
                    fail("not_test_mode", "A filament slot's colour is set in agent test mode only");
                return ToolResult::ok(ctx.run_ui([wanted] { return set_filament_colour(wanted); }));
            }
            std::vector<std::pair<std::string, double>>              tower_wanted;
            std::vector<std::pair<std::string, std::string>>         config_wanted;
            int                                                      tower_plate = -1;
            for (auto it = values.begin(); it != values.end(); ++it) {
                if (is_plate_position_key(it.key())) {
                    const json& v       = it.value();
                    const bool  indexed = v.is_object() && v.size() == 2 && v.contains("index") && v.contains("value") &&
                                         v["index"].is_number_integer() && v["value"].is_number();
                    if (!v.is_number() && !indexed)
                        throw ToolFailure(it.key() + " takes a number of mm, or {index, value}",
                                          {{"code", "invalid_value"}, {"key", it.key()}});
                    if (indexed && args.contains("plate") && v["index"].get<int>() != arg_int(args, "plate", -1))
                        fail("invalid_argument", "plate and the value's index name different plates");
                    if (indexed) {
                        tower_plate = v["index"].get<int>();
                        tower_wanted.emplace_back(it.key(), v["value"].get<double>());
                    } else
                        tower_wanted.emplace_back(it.key(), v.get<double>());
                } else if (is_project_config_key(it.key())) {
                    if (it.value().is_null())
                        fail("invalid_value", it.key() + ": a project setting takes a value");
                    config_wanted.emplace_back(it.key(), project_setting_text(it.key(), it.value()));
                } else {
                    throw ToolFailure(it.key() + " is not a project setting this command changes (wipe_tower_x/y, "
                                                 "flush_volumes_matrix, flush_multiplier, filament_map*, curr_bed_type, filament_colour); presets' "
                                                 "settings change with settings_set",
                                      {{"code", "unknown_key"}, {"key", it.key()}});
                }
            }
            // With `plate` the filament map and its mode are the plate's own.
            const bool for_plate = args.contains("plate") && std::any_of(config_wanted.begin(), config_wanted.end(),
                                                                         [](const auto& kv) { return is_plate_map_key(kv.first); });
            if (for_plate && !AgentTestMode::enabled())
                fail("not_test_mode", "A plate's own filament map is set in agent test mode only");
            return ToolResult::ok(ctx.run_ui([args, tower_wanted, config_wanted, tower_plate, for_plate] {
                Plater&        plater = ui_plater();
                PartPlateList& plates = plater.get_partplate_list();
                if (plater.is_background_process_slicing())
                    fail("slicing", "A slice is running: wait for it (app_wait) first");
                int plate = tower_plate >= 0 ? tower_plate : plate_or_current(args, plates);
                // Review fix 2026-12-18: every value is parsed and checked before anything changes (no undo step,
                // no plate or view switch on a refusal), then applied together.
                PresetBundle&      bundle = project_bundle();
                DynamicPrintConfig staged;
                std::vector<int>   own_before, own_wanted; // the plate's filament map, with for_plate
                {
                    const std::size_t filaments = bundle.filament_presets.size();
                    const auto*       nozzles   = bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
                    const std::size_t extruders = nozzles != nullptr && !nozzles->values.empty() ? nozzles->values.size() : 1;
                    for (const auto& [key, text] : config_wanted) {
                        try {
                            staged.set_deserialize_strict(key, text);
                        } catch (const std::exception& e) {
                            throw ToolFailure("Bad value for " + key + ": " + e.what(), {{"code", "invalid_value"}, {"key", key}});
                        }
                        if (for_plate && is_plate_map_key(key))
                            continue;
                        const std::string why = check_project_config_value(key, option_numbers(staged.option(key)), filaments, extruders);
                        if (!why.empty())
                            throw ToolFailure(why, {{"code", "invalid_value"}, {"key", key}});
                    }
                    if (for_plate) {
                        own_before                    = plates.get_plate(plate)->get_manual_filament_map();
                        const std::vector<double> map = option_numbers(staged.option("filament_map"));
                        const PlateMapRequest     request =
                            resolve_plate_map(staged.option("filament_map_mode") != nullptr ? staged.opt_serialize("filament_map_mode") : "",
                                              staged.option("filament_map") != nullptr ? &map : nullptr, own_before, filaments, extruders);
                        if (!request.ok)
                            throw ToolFailure(request.why, {{"code", "invalid_value"}, {"key", request.key}});
                        own_wanted = request.map;
                    }
                }
                if (!tower_wanted.empty()) {
                    if (plate < 0 || plate >= plates.get_plate_count())
                        fail("no_such_plate", "No plate " + std::to_string(plate) + ": the project has " +
                                                  std::to_string(plates.get_plate_count()));
                    if (plates.get_plate(plate)->is_locked())
                        fail("locked", "Plate " + std::to_string(plate) + " is locked");
                    plater.select_view_3D("3D");
                    if (plates.get_curr_plate_index() != plate && plater.select_plate(plate) != 0)
                        fail("not_ready", "Could not select plate " + std::to_string(plate));
                }
                DynamicPrintConfig& project = bundle.project_config;
                // Values that are there already change nothing and take no undo step.
                const bool map_changes = for_plate && own_wanted != own_before;
                bool       changes     = map_changes;
                for (const auto& [key, value] : tower_wanted)
                    changes = changes || std::abs(tower_at(project, key, plate) - value) > 1e-6;
                for (const auto& [key, text] : config_wanted)
                    if (!(for_plate && is_plate_map_key(key)))
                        changes = changes || project.option(key) == nullptr || project.opt_serialize(key) != staged.opt_serialize(key);
                if (changes) {
                    plater.take_snapshot(config_wanted.empty() ? "Move Prime Tower" : "Change Project Settings");
                    for (const auto& [key, value] : tower_wanted) {
                        const ConfigOptionFloat v(value);
                        project.option<ConfigOptionFloats>(key, true)->set_at(&v, size_t(plate), 0);
                    }
                    for (const auto& [key, text] : config_wanted)
                        if (!(for_plate && is_plate_map_key(key)))
                            project.set_key_value(key, staged.option(key)->clone());
                    if (map_changes && !plater.set_plate_filament_map_for_agent(plate, own_wanted))
                        fail("not_ready", "The plate did not take the filament map");
                    GLCanvas3D* canvas = plater.get_view3D_canvas3D();
                    if (!tower_wanted.empty() && canvas != nullptr)
                        canvas->reload_scene(true); // keeps the tower on the plate and stores where it lands
                    plater.update();
                    if (canvas != nullptr)
                        canvas->set_as_dirty();
                }
                const DynamicPrintConfig& now = project_bundle().project_config;
                json                      requested = json::object(), stored = json::object();
                bool                      moved = false;
                for (const auto& [key, value] : tower_wanted) {
                    requested[key] = value;
                    stored[key]    = tower_at(now, key, plate);
                    moved          = moved || std::abs(tower_at(now, key, plate) - value) > 1e-3;
                }
                for (const auto& [key, text] : config_wanted) {
                    requested[key] = text;
                    if (for_plate && is_plate_map_key(key))
                        stored[key] = plate_map_json(*plates.get_plate(plate))[key];
                    else
                        stored[key] = now.option(key) != nullptr ? json(now.opt_serialize(key)) : json(nullptr);
                }
                json out{{"requested", std::move(requested)}, {"values", std::move(stored)}, {"changed", changes}};
                if (std::any_of(config_wanted.begin(), config_wanted.end(), [](const auto& kv) { return is_plate_map_key(kv.first); }))
                    out["level"] = for_plate ? "plate" : "project";
                if (for_plate)
                    out["plate"] = plate;
                // A plate with its own (manual) filament map keeps it: the project-wide filament_map does not reach it.
                if (!for_plate && std::any_of(config_wanted.begin(), config_wanted.end(), [](const auto& kv) { return kv.first == "filament_map"; })) {
                    json own = json::array();
                    for (int i = 0; i < plates.get_plate_count(); ++i)
                        if (PartPlate* p = plates.get_plate(i); p != nullptr && !p->get_manual_filament_map().empty())
                            own.push_back(i);
                    out["plates_with_own_filament_map"] = std::move(own);
                }
                if (!tower_wanted.empty()) {
                    out["plate"] = plate;
                    out["moved"] = moved;
                }
                return out;
            }));
        });
    catalog.add(set);
}

}}} // namespace Slic3r::GUI::Mcp
