// The objects of the project: what there is and what is selected.
// Edge, the MCP port (OrcaSlicer #17819): object_list and object_select, under upstream's names. Upstream's
// versions sit on its Operations layer (ObjectOps), which EdgeSlicer does not have: these read the model and select
// through the object list, as a click in the list does, so the list, the 3D view and the gizmos agree.
// Scene mutations (add_shape, transform_objects, ...) are in SceneTools.cpp (mcp gaps PR-04). Not ported: clone,
// split, cut, and the rest of object ops.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/ObjectDataViewModel.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/Model.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <set>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

// MCP gaps-08: the name column's icons of an object list row, read from the key its bitmap was composed under
// (ObjectDataViewModel::UpdateBitmapForNode: warning icon name, the cut lock "cut_", any badge such as the filament
// overrides "spool", the volume type digits, then -lm / -dm). Known badges get a name; anything left over is
// listed as it stands, so a badge added later still shows up.
std::vector<std::string> name_icons_from_key(std::string key, const std::string& warning_icon_name, bool has_lock, bool is_volume)
{
    std::vector<std::string> out;
    if (key.empty())
        return out;
    auto take = [&key](const std::string& token) {
        if (token.empty())
            return false;
        const std::size_t at = key.find(token);
        if (at == std::string::npos)
            return false;
        key.erase(at, token.size());
        return true;
    };
    if (key.size() >= 3 && (key.compare(key.size() - 3, 3, "-lm") == 0 || key.compare(key.size() - 3, 3, "-dm") == 0))
        key.resize(key.size() - 3);
    if (!warning_icon_name.empty() && take(warning_icon_name))
        out.emplace_back("warning");
    if (has_lock && take("cut_"))
        out.emplace_back("cut");
    if (is_volume)
        while (!key.empty() && std::isdigit(static_cast<unsigned char>(key.back())))
            key.pop_back();
    static const std::pair<const char*, const char*> badges[] = {{"spool", "filament_overrides"}};
    for (const auto& [token, name] : badges)
        if (take(token))
            out.emplace_back(name);
    if (!key.empty())
        out.emplace_back(key);
    return out;
}

namespace {

// The object list row of an object: the icons it shows and, when it shows any in the name column, the tooltip a
// hover over them gives (ObjectList::set_tooltip_for_item at the icons, then the list's tooltip text, put back
// afterwards). Null for an object without a row. The row is scrolled into view first when it is out of sight.
json row_json(int obj_idx)
{
    ObjectList* list = wxGetApp().obj_list();
    if (list == nullptr || list->GetModel() == nullptr)
        return nullptr;
    ObjectDataViewModel* model = list->GetModel();
    const wxDataViewItem item  = model->GetItemById(obj_idx);
    if (!item.IsOk())
        return nullptr;
    const auto* node = static_cast<const ObjectDataViewModelNode*>(item.GetID());
    json name_icons  = json::array();
    for (const std::string& icon :
         name_icons_from_key(node->NameIconsKey(), node->warning_icon_name(), node->has_lock(), (node->GetType() & itVolume) != 0))
        name_icons.push_back(icon);
    json icons = json::array();
    if (node->IsActionEnabled())
        icons.push_back("settings");
    if (node->IsPrintable() == piPrintable)
        icons.push_back("printable");
    else if (node->IsPrintable() == piUnprintable)
        icons.push_back("unprintable");
    if (node->HasSupportPainting())
        icons.push_back("support_painting");
    if (node->HasColorPainting())
        icons.push_back("color_painting");
    if (node->HasAutoDropOff())
        icons.push_back("auto_drop_off");
    else if (node->HasSinking())
        icons.push_back("sinking");
    json row = {{"name_icons", name_icons}, {"icons", icons}, {"icon_tooltip", nullptr}};
    if (name_icons.empty())
        return row;
    if (list->GetSelectedItemsCount() > 1) {
        // A hover shows no tooltip while several rows are selected.
        row["icon_tooltip_unread"] = "several rows selected";
        return row;
    }
    wxDataViewColumn* name_col = nullptr;
    for (unsigned int i = 0; i < list->GetColumnCount(); ++i)
        if (wxDataViewColumn* col = list->GetColumn(i); col != nullptr && col->GetModelColumn() == (unsigned int) colName)
            name_col = col;
    if (name_col == nullptr)
        return row;
    wxRect rect = list->GetItemRect(item, name_col);
    if (rect.IsEmpty()) {
        list->EnsureVisible(item, name_col);
        rect = list->GetItemRect(item, name_col);
    }
    if (rect.IsEmpty())
        return row;
    wxWindow* const tip_window = list->GetMainWindow();
    const wxString  before     = tip_window->GetToolTipText();
    // The name column's icons sit from 2 em on, as the hover check reads them.
    list->set_tooltip_for_item(wxPoint(3 * wxGetApp().em_unit(), rect.y + rect.height / 2));
    row["icon_tooltip"] = into_u8(tip_window->GetToolTipText());
    tip_window->SetToolTip(before);
    return row;
}

// The objects selected in the 3D view, by index.
std::set<int> selected_objects(Plater& plater)
{
    std::set<int> out;
    if (GLCanvas3D* canvas = plater.canvas3D())
        for (const auto& entry : canvas->get_selection().get_content())
            out.insert(entry.first);
    return out;
}

json objects_json(Plater& plater)
{
    const Model&        model    = plater.model();
    PartPlateList&      plates   = plater.get_partplate_list();
    const std::set<int> selected = selected_objects(plater);
    json                list     = json::array();
    for (size_t i = 0; i < model.objects.size(); ++i) {
        const ModelObject* object    = model.objects[i];
        bool               printable = false;
        for (const ModelInstance* instance : object->instances)
            printable = printable || instance->printable;
        // The plate its first instance stands on, -1 for none.
        int plate = -1;
        if (!object->instances.empty())
            plate = plates.find_instance(int(i), 0);
        const BoundingBoxf3 box = object->bounding_box_exact();
        json size = box.defined ? json{box.size().x(), box.size().y(), box.size().z()} : json(nullptr);
        bool supports = false, seam = false, mm = false, fuzzy = false;
        for (const ModelVolume* volume : object->volumes) {
            if (volume == nullptr || !volume->is_model_part())
                continue;
            supports = supports || volume->is_fdm_support_painted();
            seam     = seam || volume->is_seam_painted();
            mm       = mm || volume->is_mm_painted();
            fuzzy    = fuzzy || volume->is_fuzzy_skin_painted();
        }
        list.push_back({{"index", i},
                        {"name", object->name},
                        {"instances", object->instances.size()},
                        {"parts", object->volumes.size()},
                        {"printable", printable},
                        {"plate", plate},
                        {"size_mm", std::move(size)},
                        {"selected", selected.count(int(i)) != 0},
                        {"painting",
                         {{"supports", supports},
                          {"seam", seam},
                          {"multi_material", mm},
                          {"fuzzy_skin", fuzzy}}},
                        {"row", row_json(int(i))}});
    }
    return list;
}

} // namespace

void register_object_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "object_list", L("List objects"),
        "The project's objects in the order of the object list: index (what object_select takes), name, instances, "
        "parts, printable, plate (the plate its first instance stands on, -1 for none), size_mm [x, y, z], selected, "
        "and painting {supports, seam, multi_material, fuzzy_skin} booleans (any model part painted). `row` is the "
        "object list row as drawn (null without one): `name_icons` beside the name (warning, cut, filament_overrides "
        "for the spool badge; another badge by its icon name), `icons` of the other columns (settings, printable / "
        "unprintable, support_painting, color_painting, sinking, auto_drop_off) and `icon_tooltip`, the text a hover "
        "over the name icons shows (null without name icons; with several rows selected it stays null and "
        "`icon_tooltip_unread` says why). Reading a tooltip may scroll the list to the row.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater& plater = ui_plater();
                return json{{"objects", objects_json(plater)}};
            }));
        });
    list.group = "Objects";
    catalog.add(list);

    NativeCommand select = change_tool(
        "object_select", L("Select objects"), "Objects",
        "Select whole objects by their index in object_list, as clicks in the object list do: the list, the 3D view and "
        "the gizmos follow. `objects` replaces the selection; an empty list clears it. The reply lists the objects "
        "selected afterwards. Parts and single instances are not selected by this command. A window_screenshot of "
        "the canvas on the Prepare tab shows the selection.",
        object_schema({{"objects", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"description", "Object indexes; empty clears the selection."}}}},
                      {"objects"}),
        [](const json& args, ToolContext& ctx) {
            std::vector<int> wanted;
            for (const json& item : args.at("objects")) {
                if (!item.is_number_integer())
                    fail("invalid_argument", "objects holds object indexes");
                wanted.push_back(item.get<int>());
            }
            return ToolResult::ok(ctx.run_ui([wanted] {
                Plater&     plater = ui_plater();
                Model&      model  = plater.model();
                ObjectList* list   = wxGetApp().obj_list();
                if (list == nullptr)
                    fail("not_ready", "The object list is not up yet");
                for (int index : wanted)
                    if (index < 0 || index >= int(model.objects.size()))
                        fail("no_such_object", "No object " + std::to_string(index) + ": the project has " + std::to_string(model.objects.size()));
                if (wanted.empty()) {
                    plater.deselect_all();
                    list->unselect_objects();
                } else {
                    std::vector<ObjectVolumeID> ids;
                    for (int index : wanted)
                        ids.push_back({model.objects[size_t(index)], nullptr});
                    list->select_items(ids);
                }
                json selected = json::array();
                for (int index : selected_objects(plater))
                    selected.push_back(index);
                return json{{"selected", std::move(selected)}};
            }));
        });
    catalog.add(select);
}

}}} // namespace Slic3r::GUI::Mcp
