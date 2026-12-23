// The objects of the project: what there is and what is selected.
// Edge, the MCP port (OrcaSlicer #17819): object_list and object_select, under upstream's names. Upstream's
// versions sit on its Operations layer (ObjectOps), which EdgeSlicer does not have: these read the model and select
// through the object list, as a click in the list does, so the list, the 3D view and the gizmos agree.
// Scene mutations (add_shape, transform_objects, ...) are in SceneTools.cpp (mcp gaps PR-04). Not ported: clone,
// split, cut, and the rest of object ops.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/MainFrame.hpp"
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

#include <wx/menu.h>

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

// ---- the object list's context menu (MCP gaps-08) ---------------------------------------------

// A walk of a popup menu: the entries as UiRefs names them (a submenu before its items, paths with "#2" for a
// repeated label) and the menu item of each.
struct ContextMenuWalk
{
    std::vector<MenuEntry>   entries;
    std::vector<wxMenuItem*> items;
    std::vector<int>         depths;
};

void walk_menu(wxMenu& menu, int parent, int depth, ContextMenuWalk& walk)
{
    for (wxMenuItem* item : menu.GetMenuItems()) {
        if (item == nullptr || item->IsSeparator())
            continue;
        MenuEntry e;
        e.label     = into_u8(item->GetItemLabelText());
        e.parent    = parent;
        e.id        = item->GetId();
        e.enabled   = menu_item_reachable(*item);
        e.checkable = item->IsCheckable();
        e.checked   = item->IsCheckable() && item->IsChecked();
        e.submenu   = item->IsSubMenu() && item->GetSubMenu() != nullptr;
        walk.entries.push_back(e);
        walk.items.push_back(item);
        walk.depths.push_back(depth);
        if (e.submenu)
            walk_menu(*item->GetSubMenu(), int(walk.entries.size()) - 1, depth + 1, walk);
    }
}

ContextMenuWalk walk_context_menu(wxMenu& menu)
{
    ContextMenuWalk walk;
    walk_menu(menu, -1, 0, walk);
    name_menu_entries(walk.entries, std::string());
    return walk;
}

// The menu a right-click on the row shows: the row is selected as the right-click selects it, the menu is built as
// for that popup (ObjectList::context_menu_for_selection) and its update handlers run, but it is never shown.
// `part` -1 is the object's own row. UI thread.
wxMenu& object_context_menu(int object, int part)
{
    Plater&     plater = ui_plater();
    Model&      model  = plater.model();
    ObjectList* list   = wxGetApp().obj_list();
    MainFrame*  frame  = wxGetApp().mainframe;
    if (list == nullptr || frame == nullptr)
        fail("not_ready", "The object list is not up yet");
    if (object < 0 || object >= int(model.objects.size()))
        fail("no_such_object", "No object " + std::to_string(object) + ": the project has " + std::to_string(model.objects.size()));
    ModelObject* mo = model.objects[size_t(object)];
    ModelVolume* mv = nullptr;
    if (part >= 0) {
        if (part >= int(mo->volumes.size()))
            fail("no_such_part", "Object " + std::to_string(object) + " has " + std::to_string(mo->volumes.size()) + " parts");
        if (mo->volumes.size() == 1)
            fail("no_such_part", "An object of one part has no part rows: leave part out");
        mv = mo->volumes[size_t(part)];
    }
    if (GLCanvas3D* canvas = plater.get_current_canvas3D(); canvas != nullptr && canvas->get_canvas_type() == GLCanvas3D::ECanvasType::CanvasPreview)
        fail("not_shown", "The object list shows no context menu on the Preview tab: view_set {\"tab\": \"prepare\"} first");
    list->select_items(std::vector<ObjectVolumeID>{{mo, mv}});
    wxMenu* menu = list->context_menu_for_selection(true);
    if (menu == nullptr)
        fail("no_menu", "That row shows no context menu");
    update_menu_ui(*menu, *frame);
    return *menu;
}

// Sends an entry's menu event where its handler is bound: its menu, the menus it hangs under, then the 3D scene's
// panel and the main window (append_menu_item binds on the menu, a parent menu or a window).
void send_menu_event(wxMenuItem& item, int checked)
{
    const int id = item.GetId();
    for (wxMenu* menu = item.GetMenu(); menu != nullptr; menu = menu->GetParent())
        if (menu->SendEvent(id, checked))
            return;
    wxCommandEvent event(wxEVT_MENU, id);
    event.SetInt(checked);
    if (Plater* plater = wxGetApp().plater(); plater != nullptr && plater->GetEventHandler()->ProcessEvent(event))
        return;
    if (MainFrame* frame = wxGetApp().mainframe)
        frame->GetEventHandler()->ProcessEvent(event);
}

json object_menu_target(const json& args, int& object, int& part)
{
    object = arg_int(args, "object", -1);
    part   = arg_int(args, "part", -1);
    json target = {{"object", object}};
    if (part >= 0)
        target["part"] = part;
    return target;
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

    // MCP gaps-08: the object list's right-click menu, which a person opens on a row and the MCP cannot pop up.
    const json menu_target_props = {
        {"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
        {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "A part's index in the object (its part row); leave out for the object's row."}}}};

    NativeCommand menu = change_tool(
        "object_menu", L("List an object's context menu"), "Objects",
        "Lists the menu a right-click on an object's row in the object list shows (or on a part's row with `part`), "
        "without showing it: the row is selected as the right-click selects it, the menu is built as for the popup "
        "and its update handlers run. `entries` in order, each with `path` (labels joined by >, what "
        "object_menu_click takes), label, kind (item, or menu for a submenu, whose entries follow), enabled (also "
        "false under a disabled submenu), checked for a check item, depth and help. Refused with not_shown on the "
        "Preview tab and no_such_part for a part index of a one-part object (it has no part rows). Prepare only; "
        "the 3D view's own right-click menu is the same menu for a selected object.",
        object_schema({{"object", menu_target_props["object"]}, {"part", menu_target_props["part"]}}, {"object"}),
        [](const json& args, ToolContext& ctx) {
            int        object = -1, part = -1;
            const json target = object_menu_target(args, object, part);
            return ToolResult::ok(ctx.run_ui([object, part, target] {
                const ContextMenuWalk walk = walk_context_menu(object_context_menu(object, part));
                json                  list = json::array();
                for (std::size_t i = 0; i < walk.entries.size(); ++i) {
                    const MenuEntry& e    = walk.entries[i];
                    json             line = {{"path", e.path},
                                             {"label", e.label},
                                             {"kind", e.submenu ? "menu" : "item"},
                                             {"enabled", e.enabled},
                                             {"depth", walk.depths[i]}};
                    if (e.checkable)
                        line["checked"] = e.checked;
                    if (const std::string help = into_u8(walk.items[i]->GetHelp()); !help.empty())
                        line["help"] = help;
                    list.push_back(std::move(line));
                }
                json out       = target;
                out["entries"] = std::move(list);
                return out;
            }));
        });
    catalog.add(menu);

    NativeCommand menu_click = change_tool(
        "object_menu_click", L("Click an object's context menu entry"), "Objects",
        "Clicks one entry of the menu a right-click on an object's row (or a part's row with `part`) shows, as a "
        "person picks it from the popup: `path` as object_menu lists it (\"Split>To objects\"). A check item is "
        "toggled. The click is queued and runs after the reply, so follow with app_wait (`dialog` when the entry "
        "opens one, else `idle`) and read the outcome back (object_list, settings_get, widget_list). Labels match "
        "without regard to case and a trailing \"...\"; a label repeated among its siblings is \"Label #2\" from its "
        "second time on. Refused with no_such_entry, disabled, or invalid_argument for a submenu (give one of its "
        "entries); `menu` then lists what there is. A file dialog it opens is cancelled as any is in this test mode, "
        "and a program it would start is refused.",
        object_schema({{"object", menu_target_props["object"]},
                       {"part", menu_target_props["part"]},
                       {"path", prop("string", "The entry's path as object_menu lists it, e.g. \"Split>To objects\".")}},
                      {"object", "path"}),
        [](const json& args, ToolContext& ctx) {
            int         object = -1, part = -1;
            json        target = object_menu_target(args, object, part);
            const std::string path = arg_string(args, "path");
            if (path.empty())
                fail("invalid_argument", "path names the entry, as object_menu lists it");
            ModalTracker* modals = &ctx.runtime().modals();
            return ToolResult::ok(ctx.run_ui([object, part, path, target, modals] {
                const ContextMenuWalk walk = walk_context_menu(object_context_menu(object, part));
                std::string           err;
                json                  details;
                const MenuEntry*      entry = find_menu_entry(walk.entries, path, std::string(), err, details);
                if (entry == nullptr) {
                    // find_menu_entry says why: no such entry, a submenu, or a disabled entry.
                    std::string code = "no_such_entry";
                    for (const MenuEntry& e : walk.entries)
                        if (err.find("\"" + e.path + "\"") != std::string::npos)
                            code = e.submenu ? "invalid_argument" : "disabled";
                    throw ToolFailure(err, {{"code", code}, {"menu", details}});
                }
                const std::string chosen = entry->path;
                // As a person's pick: once the popup has closed, from the menu as it stands then.
                wxGetApp().CallAfter([chosen, modals] {
                    if (modals->top() != nullptr) // a dialog opened between the reply and this
                        return;
                    ObjectList* list  = wxGetApp().obj_list();
                    MainFrame*  frame = wxGetApp().mainframe;
                    if (list == nullptr || frame == nullptr)
                        return;
                    wxMenu* again = list->context_menu_for_selection(true);
                    if (again == nullptr)
                        return;
                    update_menu_ui(*again, *frame);
                    const ContextMenuWalk now = walk_context_menu(*again);
                    wxMenuItem*           item = nullptr;
                    for (std::size_t i = 0; i < now.entries.size(); ++i)
                        if (now.entries[i].path == chosen && !now.entries[i].submenu && now.entries[i].enabled)
                            item = now.items[i];
                    if (item == nullptr)
                        return;
                    int checked = -1;
                    if (item->IsCheckable()) {
                        item->Check(!item->IsChecked());
                        checked = item->IsChecked() ? 1 : 0;
                    }
                    send_menu_event(*item, checked);
                });
                json out      = target;
                out["queued"]  = true;
                out["clicked"] = chosen;
                return out;
            }));
        });
    catalog.add(menu_click);
}

}}} // namespace Slic3r::GUI::Mcp
