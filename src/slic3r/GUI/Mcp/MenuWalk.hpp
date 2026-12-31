#pragma once

// A popup menu as the commands read it: its entries in order, a submenu before its items, each with the path UiRefs
// gives it. Used by object_menu (a menu read without opening it) and menu_list (a menu that is open). UI thread only.

#include "UiRefs.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

class wxMenu;
class wxMenuItem;

namespace Slic3r { namespace GUI { namespace Mcp {

struct ContextMenuWalk
{
    std::vector<MenuEntry>   entries;
    std::vector<wxMenuItem*> items;  // the menu item of each entry
    std::vector<int>         depths; // 0 at the top
};

// The menu as it stands; its update handlers are not run here.
ContextMenuWalk walk_context_menu(wxMenu& menu);
// [{path, label, kind: "menu" | "item", enabled, depth, checked?, help?}].
nlohmann::json menu_entries_json(const ContextMenuWalk& walk);
// The entry `path` names. Throws ToolFailure with no_such_entry, disabled, or invalid_argument for a submenu, and
// `menu`: what there is to pick.
const MenuEntry& pick_menu_entry(const ContextMenuWalk& walk, const std::string& path);
// The item of an entry that can still be picked, by the path pick_menu_entry() gave; nullptr when it cannot.
wxMenuItem* find_menu_item_by_path(wxMenu& menu, const std::string& path);

}}} // namespace Slic3r::GUI::Mcp
