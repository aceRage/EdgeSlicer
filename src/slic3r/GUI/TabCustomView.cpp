// The "Custom" settings view on a settings tab: what the user hides and shows again with a right-click on a setting,
// a section title or a page. The layout itself is libslic3r/CustomView.hpp, kept by GUI_App::custom_view().

#include "Tab.hpp"

#include "AgentMenu.hpp"
#include "CustomViewDialog.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "ParamsPanel.hpp"
#include "Widgets/TabCtrl.hpp"
#include "Widgets/TabWrap.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/CustomView.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <wx/control.h>
#include <wx/menu.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI {

CustomViewKind Tab::custom_view_kind() const
{
    switch (m_type) {
    case Preset::TYPE_PRINT:
    case Preset::TYPE_MODEL: return CustomViewKind::Process; // the object, part and layer tabs show the process pages
    case Preset::TYPE_FILAMENT: return CustomViewKind::Filament;
    case Preset::TYPE_PRINTER:
        return static_cast<const TabPrinter*>(this)->m_printer_technology == ptFFF ? CustomViewKind::Printer : CustomViewKind::None;
    default: return CustomViewKind::None;
    }
}

const CustomViewSets* Tab::custom_view_sets() const
{
    const CustomViewKind kind = custom_view_kind();
    if (kind == CustomViewKind::None || wxGetApp().get_view_choice() != ViewChoice::Custom)
        return nullptr;
    return wxGetApp().custom_view().layout().sets(kind);
}

ViewFilter Page::filter_for(const ConfigOptionsGroup& group, const ViewFilter& filter) const
{
    ViewFilter out = filter;
    if (filter.custom != nullptr) {
        out.picked           = view_key == CustomViewSets::frequent_page;
        out.container_hidden = filter.custom->page_hidden(view_key) || (!out.picked && filter.custom->section_hidden(view_key, group.view_key));
    }
    return out;
}

void TabPrint::update_frequent_page()
{
    const auto it = std::find_if(m_pages.begin(), m_pages.end(), [](const PageShp& page) { return page->view_key == CustomViewSets::frequent_page; });
    if (it == m_pages.end()) // the plate's settings
        return;
    const PageShp      page  = *it;
    const bool         items = m_type != Preset::TYPE_PRINT;
    const FrequentPage rows  = frequent_page_rows(custom_view_sets(), items);
    if (rows == m_frequent_rows)
        return;

    // A field in use takes over its text first, which may build the page again.
    if (wxWindow* focus = wxWindow::FindFocus(); page_shown(*page) && focus != nullptr && m_page_view->IsDescendant(focus))
        m_page_view->SetFocusIgnoringChildren();
    const bool shown  = m_active_page == page.get() && page_shown(*page);
    int        column = 0, row = 0;
    if (shown) {
        m_page_view->GetViewStart(&column, &row);
        m_page_view->Freeze();
        clear_pages();
    }

    m_frequent_rows = rows;
    page->m_optgroups.clear();
    if (rows == frequent_page_rows(nullptr, items))
        page->m_optgroups = m_default_frequent;
    else {
        // A setting that is no row here now (an object cannot override it, another version had it) is left out.
        const auto add = [&](ConfigOptionsGroup& copies, const std::string& key) {
            for (const PageShp& from : m_pages)
                for (const ConfigOptionsGroupShp& group : from->m_optgroups)
                    for (const Line& line : group->get_lines())
                        if (from != page && line_view_key(line) == key && group->can_copy_line(line)) {
                            copies.append_copy(*group, line);
                            copies.have_sys_config = group->have_sys_config;
                            return;
                        }
        };
        for (const FrequentSection& section : rows) {
            wxString icon = section.id.empty() ? "" : "param_settings";
            for (const PageShp& from : m_pages)
                for (const ConfigOptionsGroupShp& group : from->m_optgroups)
                    if (!section.section.empty() && from->view_key == section.page && group->view_key == section.section)
                        icon = group->icon;
            const bool                  named  = !section.name.empty();
            const ConfigOptionsGroupShp copies = page->new_optgroup(from_u8(named ? section.name : section.section), icon, -1, false, section.id);
            copies->own_title = named;
            for (const std::string& key : section.keys)
                add(*copies, key);
            if (copies->get_lines().empty())
                page->m_optgroups.pop_back();
        }
    }

    if (shown) {
        if (!page->m_optgroups.empty())
            activate_selected_page([]() {});
        m_parent->Layout();
        m_page_view->Scroll(column, row);
        m_page_view->Thaw();
    }
}

namespace {

// One entry of the menu.
struct ViewMenuEntry
{
    wxString                             text;
    std::function<void(CustomViewSets&)> change;
    std::set<std::string>                hides; // settings it hides: one opened from search goes too
    bool                                 enabled = true;
    std::function<bool()>                ask     = nullptr; // before the change; false: no change
    std::vector<ViewMenuEntry>           below   = {};      // it is a submenu of these
};

// "Fold all on this page" and "Unfold all on this page" in the menu of a section's title.
struct FoldMenuEntry
{
    wxString              text;
    bool                  enabled;
    std::function<void()> fold;
};

std::vector<FoldMenuEntry> fold_entries(Tab& tab, const Page& page, const std::string& clicked)
{
    std::vector<FoldMenuEntry>     out;
    const std::vector<std::string> sections = tab.foldable_sections(page);
    if (sections.empty())
        return out;
    for (const bool fold : {true, false})
        out.push_back({fold ? _L("Fold all on this page") : _L("Unfold all on this page"),
                       std::any_of(sections.begin(), sections.end(),
                                   [&](const std::string& section) { return tab.section_folded(page.view_key, section) != fold; }),
                       [&tab, key = page.view_key, sections, clicked, fold]() {
                           if (wxGetApp().checked_tab(&tab))
                               tab.fold_sections(key, sections, fold, clicked);
                       }});
    return out;
}

void add_keys(std::set<std::string>& keys, const Line& line)
{
    for (const std::string& id : line_option_ids(line))
        keys.insert(SettingsViewKeys::base_key(id));
}

void add_keys(std::set<std::string>& keys, ConfigOptionsGroup& group)
{
    for (const Line& line : group.get_lines())
        add_keys(keys, line);
}

// Asks for a section's name, then changes the layout with it.
ViewMenuEntry name_entry(Tab& tab, const wxString& text, const wxString& now, std::function<void(CustomViewSets&, const std::string&)> change)
{
    auto name = std::make_shared<std::string>();
    ViewMenuEntry out{text, [name, change](CustomViewSets& s) { change(s, *name); }, {}};
    out.ask = [&tab, name, now]() {
        *name = wxGetApp().checked_tab(&tab) ? ask_frequent_section_name(&tab, now) : std::string();
        return !name->empty();
    };
    return out;
}

// Adds the setting to "Frequent" or moves it there: a submenu of the sections.
ViewMenuEntry place_entry(Tab& tab, const wxString& text, const FrequentPage& page, const std::string& key)
{
    ViewMenuEntry out{text, nullptr, {}};
    for (const FrequentSection& section : page)
        out.below.push_back({wxControl::EscapeMnemonics(frequent_section_title(section)),
                             [key, id = section.id](CustomViewSets& s) { s.place_frequent(key, id); }, {},
                             std::find(section.keys.begin(), section.keys.end(), key) == section.keys.end()});
    out.below.push_back(name_entry(tab, _L("New section") + dots, wxString(), [key](CustomViewSets& s, const std::string& name) {
        s.place_frequent(key, s.add_frequent_section(name));
    }));
    return out;
}

// What to do with a section of "Frequent". One without settings here is not on the page: it is passed in one go.
std::vector<ViewMenuEntry> frequent_section_entries(Tab& tab, const Page& page, const CustomViewSets& sets, const std::string& id)
{
    std::vector<ViewMenuEntry> out;
    const int                  at = sets.frequent_section(id);
    if (at < 1)
        return out;
    out.push_back(name_entry(tab, _L("Rename section") + dots, frequent_section_title(sets.frequent_list()[at]),
                             [id](CustomViewSets& s, const std::string& name) { s.rename_frequent_section(id, name); }));
    std::vector<std::string> shown;
    for (const ConfigOptionsGroupShp& group : page.m_optgroups)
        if (sets.frequent_section(group->view_key) > 0)
            shown.push_back(group->view_key);
    const auto here = std::find(shown.begin(), shown.end(), id);
    for (const bool up : {true, false}) {
        const bool        can   = here != shown.end() && (up ? here != shown.begin() : here + 1 != shown.end());
        const std::string other = can ? *(up ? here - 1 : here + 1) : std::string();
        out.push_back({up ? _L("Move up") : _L("Move down"),
                       [id, other, up](CustomViewSets& s) {
                           while (s.frequent_section(other) > 0 && s.can_move_frequent_section(id, up) &&
                                  (s.frequent_section(id) < s.frequent_section(other)) != up)
                               s.move_frequent_section(id, up);
                       }, {}, can});
    }
    out.push_back({_L("Remove section from Frequent"), [id](CustomViewSets& s) { s.remove_frequent_section(id); }, {}});
    return out;
}

// "Add section to Frequent", the whole of it also where an object's tab shows less.
void add_section_entry(std::vector<ViewMenuEntry>& entries, const std::string& page, const std::string& section)
{
    CustomViewNames        names;
    const CustomViewEditor editor(read_custom_view_catalogue(names), wxGetApp().custom_view().layout(), wxGetApp().developer_mode_on(),
                                  wxGetApp().preset_bundle != nullptr && wxGetApp().preset_bundle->is_bbl_vendor());
    const auto&            pages = editor.catalogue().process;
    for (size_t p = 0; p < pages.size(); ++p)
        for (size_t s = 0; s < pages[p].sections.size(); ++s)
            if (pages[p].key == page && pages[p].sections[s].key == section)
                if (const std::vector<std::string> keys = editor.rows_for_frequent(p, s); !keys.empty())
                    entries.push_back({_L("Add section to Frequent"), [page, section, keys](CustomViewSets& sets) { sets.add_frequent_section(page, section, keys); },
                                       {}, editor.can_add_to_frequent(p, s)});
}

wxString page_entry(bool hide, const wxString& name, bool extruders)
{
    if (extruders)
        return hide ? _L("Hide the extruder pages") : _L("Show the extruder pages");
    return wxString::Format(hide ? _L("Hide page \"%s\"") : _L("Show page \"%s\""), name);
}

wxString section_entry(bool hide, const wxString& title)
{
    if (title.empty())
        return hide ? _L("Hide this section") : _L("Show this section");
    return wxString::Format(hide ? _L("Hide section \"%s\"") : _L("Show section \"%s\""), _(title));
}

} // namespace

// Whether a page would be left with `sets`, not counting what shows only for now (a changed or an opened setting) and
// the copies on "Frequent".
bool Tab::custom_view_keeps_a_page(const CustomViewSets& sets) const
{
    ViewFilter filter  = view_filter();
    filter.custom      = &sets;
    filter.changed     = nullptr;
    filter.revealed    = nullptr;
    filter.unsaved     = nullptr;
    for (const PageShp& page : m_pages)
        for (const ConfigOptionsGroupShp& group : page->m_optgroups)
            if (page->view_key != CustomViewSets::frequent_page && group->is_visible(page->filter_for(*group, filter)))
                return true;
    return false;
}

// The entries, those that fold, and "Customize view..." opening at `page` (not for settings without a Custom view).
// `strip`: the sidebar, whose pages the menu also turns from tabs into icons and back.
static bool choose_from_menu(Tab& tab, wxWindow* where, const std::vector<ViewMenuEntry>& choices, const std::string& page,
                             const std::vector<FoldMenuEntry>& folds = {}, const ParamsPanel* strip = nullptr)
{
    const int  first      = wxID_HIGHEST + 1;
    const int  customize  = 0;
    const int  tabs       = 1;
    const int  icons      = 2;
    const int  first_fold = 3;
    const int  first_pick = first_fold + int(folds.size());
    const bool views      = tab.custom_view_kind() != CustomViewKind::None;
    wxMenu    menu;
    std::vector<const ViewMenuEntry*> picks;
    const auto append = [&](wxMenu& to, const ViewMenuEntry& entry) {
        wxMenuItem* item = to.Append(first + first_pick + int(picks.size()), entry.text);
        picks.push_back(&entry);
        item->Enable(entry.enabled);
        if (!entry.hides.empty()) {
            // The last page stays.
            CustomViewSets sets = *tab.custom_view_sets();
            entry.change(sets);
            item->Enable(tab.custom_view_keeps_a_page(sets));
        }
    };
    for (const ViewMenuEntry& entry : choices)
        if (entry.below.empty())
            append(menu, entry);
        else {
            auto* places = new wxMenu;
            for (const ViewMenuEntry& place : entry.below) {
                if (place.ask) // "New section..."
                    places->AppendSeparator();
                append(*places, place);
            }
            menu.AppendSubMenu(places, entry.text);
        }
    if (!choices.empty())
        menu.AppendSeparator();
    for (size_t i = 0; i < folds.size(); ++i)
        menu.Append(first + first_fold + int(i), folds[i].text)->Enable(folds[i].enabled);
    if (!folds.empty() && views)
        menu.AppendSeparator();
    if (views)
        menu.Append(first + customize, _L("Customize view") + dots);
    const bool icons_set = wxGetApp().app_config->get(SETTING_SETTINGS_PAGES) == OPTION_SETTINGS_PAGES_ICONS;
    if (strip != nullptr) {
        menu.AppendSeparator();
        menu.AppendRadioItem(first + tabs, _L("Text tabs"));
        menu.AppendRadioItem(first + icons, _L("Icons beside the sidebar"))->Enable(icons_set || strip->page_icons_fit());
        menu.Check(first + (icons_set ? icons : tabs), true);
    }
    const int picked = popup_menu_selection(where, menu) - first;
    // Later, as the changes below: the click came from a title of the page.
    if (picked >= first_fold && picked < first_fold + int(folds.size()))
        wxGetApp().CallAfter(folds[size_t(picked - first_fold)].fold);
    if (picked == customize)
        wxGetApp().CallAfter([&tab, page]() { show_custom_view_dialog(&tab, tab.custom_view_kind(), page); });
    // Later: the strip the click came from is hidden.
    if (strip != nullptr && (picked == tabs || picked == icons) && (picked == icons) != icons_set)
        wxGetApp().CallAfter([to_icons = picked == icons]() {
            if (ParamsPanel* params = wxGetApp().params_panel(); params != nullptr)
                params->set_page_icons(to_icons);
        });
    if (picked < first_pick || picked >= first_pick + int(picks.size()))
        return true;
    // Later: the change rebuilds the page the click came from.
    wxGetApp().CallAfter([kind = tab.custom_view_kind(), choice = *picks[size_t(picked - first_pick)]]() {
        if (choice.ask && !choice.ask())
            return;
        for (const std::string& key : choice.hides)
            wxGetApp().settings_view_revealed().erase(key);
        wxGetApp().change_custom_view([&](CustomViewLayout& layout) {
            if (CustomViewSets* sets = layout.sets(kind))
                choice.change(*sets);
        });
    });
    return true;
}

bool Tab::show_custom_view_menu(const Page& page, ConfigOptionsGroup& group, const Line* line, wxWindow* where)
{
    const std::vector<FoldMenuEntry> folds = line == nullptr ? fold_entries(*this, page, group.view_key) : std::vector<FoldMenuEntry>();
    if (custom_view_kind() == CustomViewKind::None && folds.empty())
        return false;
    const CustomViewSets* sets = custom_view_sets();
    if (sets == nullptr) // another view: only the window
        return choose_from_menu(*this, where, {}, page.view_key, folds);
    std::vector<ViewMenuEntry> choices;
    if (const std::string key = line != nullptr ? line_view_key(*line) : std::string();
        !key.empty() && custom_view_kind() == CustomViewKind::Process && (sets->on_frequent(key) || group.can_copy_line(*line))) {
        const bool add      = !sets->on_frequent(key);
        const bool sections = sets->frequent_list().size() > 1;
        if (!add && page.view_key == CustomViewSets::frequent_page)
            choices.push_back(place_entry(*this, _L("Move to section"), sets->frequent_list(), key));
        if (add && sections)
            choices.push_back(place_entry(*this, _L("Add to Frequent"), sets->frequent_list(), key));
        else
            choices.push_back({add ? _L("Add to Frequent") : _L("Remove from Frequent"), [key, add](CustomViewSets& s) { s.set_frequent(key, add); }, {}});
    }
    if (page.view_key == CustomViewSets::frequent_page) { // the rest is for the setting's own page
        if (line == nullptr)
            choices = frequent_section_entries(*this, page, *sets, group.view_key);
        return choose_from_menu(*this, where, choices, page.view_key, folds);
    }
    if (line == nullptr && custom_view_kind() == CustomViewKind::Process)
        add_section_entry(choices, page.view_key, group.view_key);
    if (const std::string key = line != nullptr ? line_view_key(*line) : std::string(); !key.empty()) {
        if (sets->hidden_keys.count(key) != 0) {
            ViewFilter base = view_filter();
            base.custom = nullptr;
            base.changed = base.revealed = nullptr;
            const bool base_shows = Slic3r::shown(line_show(base, line_option_ids(*line), line_mode(*line)));
            choices.push_back({_L("Show this setting again"), [key, base_shows](CustomViewSets& s) { s.show_key(key, base_shows); }, {}});
        } else {
            ViewMenuEntry hide{_L("Hide this setting"), [key](CustomViewSets& s) { s.hide_key(key); }, {}};
            add_keys(hide.hides, *line);
            choices.push_back(std::move(hide));
        }
    }
    const std::string page_key = page.view_key, section = group.view_key;
    {
        const bool hide = !sets->section_hidden(page_key, section);
        ViewMenuEntry     choice{section_entry(hide, group.title), [page_key, section, hide](CustomViewSets& s) { s.hide_section(page_key, section, hide); }, {}};
        if (hide)
            add_keys(choice.hides, group);
        // A section of notes only has no setting to name; it takes the same check.
        if (hide && choice.hides.empty())
            choice.hides.insert(std::string());
        choices.push_back(std::move(choice));
    }
    if (sets->page_hidden(page_key))
        choices.push_back({page_entry(false, translate_category(page.title(), m_type), page_key == extruder_page_view_key),
                           [page_key](CustomViewSets& s) { s.hide_page(page_key, false); }, {}});
    return choose_from_menu(*this, where, choices, page_key, folds);
}

bool Tab::show_custom_view_page_menu(int item, wxWindow* where)
{
    if (custom_view_kind() == CustomViewKind::None)
        return false;
    const CustomViewSets* sets = custom_view_sets();
    // The settings windows keep their tabs.
    const ParamsPanel* strip = dynamic_cast<TabWrap*>(m_tabctrl) != nullptr ? wxGetApp().params_panel() : nullptr;
    std::vector<ViewMenuEntry> choices;
    const wxString      name = item >= 0 && item < int(m_tabctrl->GetCount()) ? m_tabctrl->GetItemText(item) : wxString();
    const auto          clicked = std::find_if(m_pages.begin(), m_pages.end(), [&](const PageShp& page) {
        return !name.empty() && translate_category(page->title(), m_type) == name;
    });
    const std::string clicked_key = clicked != m_pages.end() ? (*clicked)->view_key : std::string();
    if (sets == nullptr)
        return choose_from_menu(*this, where, {}, clicked_key, {}, strip);
    if (clicked != m_pages.end()) {
        const std::string key = (*clicked)->view_key;
        if (!sets->page_hidden(key)) {
            ViewMenuEntry hide{page_entry(true, name, key == extruder_page_view_key), [key](CustomViewSets& s) { s.hide_page(key); }, {std::string()}};
            for (const PageShp& page : m_pages)
                if (page->view_key == key)
                    for (const ConfigOptionsGroupShp& group : page->m_optgroups)
                        add_keys(hide.hides, *group);
            choices.push_back(std::move(hide));
        }
        for (const ConfigOptionsGroupShp& group : (*clicked)->m_optgroups)
            if (const std::string section = group->view_key; sets->section_hidden(key, section))
                choices.push_back({section_entry(false, group->title), [key, section](CustomViewSets& s) { s.hide_section(key, section, false); }, {}});
    }
    std::set<std::string> listed;
    for (const PageShp& page : m_pages)
        if (const std::string key = page->view_key; sets->page_hidden(key) && !page->m_optgroups.empty() && listed.insert(key).second)
            choices.push_back({page_entry(false, translate_category(page->title(), m_type), key == extruder_page_view_key),
                               [key](CustomViewSets& s) { s.hide_page(key, false); }, {}});
    return choose_from_menu(*this, where, choices, clicked_key, {}, strip);
}

void Tab::bind_custom_view_page_menu()
{
    // The sidebar's strip paints its items itself. (Its right-button press is swallowed in create_preset_tab(), so no
    // context menu event follows on every system.)
    if (auto* tabs = dynamic_cast<TabWrap*>(m_tabctrl)) {
        tabs->Bind(wxEVT_RIGHT_UP, [this, tabs](wxMouseEvent& event) {
            if (!show_custom_view_page_menu(tabs->HitTest(event.GetPosition()), tabs))
                event.Skip();
        });
        return;
    }
    // The dialogs' strip is a row of buttons.
    m_tabctrl->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent& event) {
        int item = -1;
        if (auto* button = dynamic_cast<wxWindow*>(event.GetEventObject()); button != nullptr && button != m_tabctrl)
            for (unsigned int i = 0; i < m_tabctrl->GetCount(); ++i)
                if (m_tabctrl->GetItemText(i) == button->GetLabel())
                    item = int(i);
        if (!show_custom_view_page_menu(item, m_tabctrl))
            event.Skip();
    });
}

std::set<std::string> Tab::changed_settings()
{
    std::set<std::string> keys = settings_off_system_preset();
    keys.merge(settings_not_saved());
    return keys;
}

std::vector<const Page*> Tab::pages_hidden_by_user() const
{
    std::vector<const Page*> out;
    ViewFilter               filter = view_filter();
    if (filter.custom == nullptr)
        return out;
    filter.custom = nullptr;
    for (const PageShp& page : m_pages)
        if (!page->get_show() && std::any_of(page->m_optgroups.begin(), page->m_optgroups.end(),
                                             [&](const ConfigOptionsGroupShp& group) { return group->is_visible(filter); }))
            out.push_back(page.get());
    return out;
}

void Tab::reveal_hidden_settings(const Page& page)
{
    const ViewFilter filter = view_filter();
    for (const ConfigOptionsGroupShp& group : page.m_optgroups)
        for (const Line* line : group->lines_hidden_by_user(page.filter_for(*group, filter)))
            add_keys(wxGetApp().settings_view_revealed(), *line);
    update_visibility();
}

}} // namespace Slic3r::GUI
