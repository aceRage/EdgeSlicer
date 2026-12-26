#include "MenuWalk.hpp"

#include "UiInspector.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI.hpp"

#include <wx/menu.h>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

void walk_submenu(wxMenu& menu, int parent, int depth, ContextMenuWalk& walk)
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
            walk_submenu(*item->GetSubMenu(), int(walk.entries.size()) - 1, depth + 1, walk);
    }
}

} // namespace

ContextMenuWalk walk_context_menu(wxMenu& menu)
{
    ContextMenuWalk walk;
    walk_submenu(menu, -1, 0, walk);
    name_menu_entries(walk.entries, std::string());
    return walk;
}

json menu_entries_json(const ContextMenuWalk& walk)
{
    json list = json::array();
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
    return list;
}

const MenuEntry& pick_menu_entry(const ContextMenuWalk& walk, const std::string& path)
{
    std::string err;
    json        details;
    if (const MenuEntry* entry = find_menu_entry(walk.entries, path, std::string(), err, details))
        return *entry;
    // find_menu_entry says why: no such entry, a submenu, or a disabled entry.
    std::string code = "no_such_entry";
    for (const MenuEntry& e : walk.entries)
        if (err.find("\"" + e.path + "\"") != std::string::npos)
            code = e.submenu ? "invalid_argument" : "disabled";
    throw ToolFailure(err, {{"code", code}, {"menu", details}});
}

wxMenuItem* find_menu_item_by_path(wxMenu& menu, const std::string& path)
{
    const ContextMenuWalk walk = walk_context_menu(menu);
    for (std::size_t i = 0; i < walk.entries.size(); ++i)
        if (walk.entries[i].path == path && !walk.entries[i].submenu && walk.entries[i].enabled)
            return walk.items[i];
    return nullptr;
}

}}} // namespace Slic3r::GUI::Mcp
