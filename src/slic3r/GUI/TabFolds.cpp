// The sections of a settings page folded to their title ("Seam", "Precision"). What is folded is
// libslic3r/SettingsFolds.hpp, kept by GUI_App::settings_folds(); how a section hides its rows is
// ConfigOptionsGroup::apply_fold().

#include "Tab.hpp"

#include "GUI_App.hpp"
#include "OptionsGroup.hpp"

#include "libslic3r/SettingsFolds.hpp"
#include "libslic3r/SettingsView.hpp"

#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/window.h>
#include <wx/wupdlock.h>

#include <algorithm>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI {

SettingsFoldKind Tab::fold_kind() const
{
    switch (m_type) {
    case Preset::TYPE_PRINTER: return SettingsFoldKind::Printer;
    case Preset::TYPE_FILAMENT:
    case Preset::TYPE_SLA_MATERIAL: return SettingsFoldKind::Filament;
    default: return SettingsFoldKind::Process; // the plate, object, part and layer tabs too
    }
}

bool Tab::section_folded(const std::string& page, const std::string& section) const
{
    return wxGetApp().settings_folds().folded(fold_kind(), page, section) && !m_fold_visit.opens(page, section);
}

int Tab::changed_settings_count(const ConfigOptionsGroup& group) const
{
    std::vector<std::string> keys;
    for (const auto& option : group.opt_map())
        keys.push_back(option.first);
    for (const Line& line : group.get_lines()) // "extruders_count" is in no group's map
        for (const std::string& id : line_option_ids(line))
            keys.push_back(id);
    return count_changed_settings(keys);
}

bool Tab::page_shown(const Page& page) const
{
    return page.vsizer() != nullptr && std::any_of(page.m_optgroups.begin(), page.m_optgroups.end(), [&page](const ConfigOptionsGroupShp& group) {
               return group->sizer != nullptr && page.vsizer()->GetItem(group->sizer) != nullptr;
           });
}

std::vector<std::string> Tab::foldable_sections(const Page& page) const
{
    std::vector<std::string> out;
    for (const ConfigOptionsGroupShp& group : page.m_optgroups)
        if (group->m_is_folded && group->stb != nullptr && group->stb->IsShown())
            out.push_back(group->view_key);
    return out;
}

void Tab::apply_folds()
{
    if (m_active_page != nullptr)
        for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
            group->apply_fold();
}

namespace {

bool names_section(const std::vector<std::string>& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); }

bool sizer_holds(const wxSizer& sizer, const wxWindow* window)
{
    for (const wxSizerItem* item : sizer.GetChildren()) {
        if (item->IsSizer() && sizer_holds(*item->GetSizer(), window))
            return true;
        for (const wxWindow* w = window; item->IsWindow() && w != nullptr && !w->IsTopLevel(); w = w->GetParent())
            if (w == item->GetWindow())
                return true;
    }
    return false;
}

// Pixels from the top of the page, wherever it is scrolled to.
int top_on_page(const wxWindow& view, const wxWindow& window, int scrolled)
{
    return window.GetScreenPosition().y - view.GetScreenPosition().y + scrolled;
}

} // namespace

void Tab::fold_sections(const std::string& page, const std::vector<std::string>& sections, bool folded, const std::string& clicked)
{
    const auto shown_here = [this, &page]() { return m_active_page != nullptr && m_active_page->view_key == page && page_shown(*m_active_page); };

    if (folded && shown_here())
        if (const wxWindow* focus = wxWindow::FindFocus(); focus != nullptr)
            for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
                if (group->sizer != nullptr && names_section(sections, group->view_key) && sizer_holds(*group->sizer, focus)) {
                    // The field takes over its text when it loses the focus. That may build the page again, or end
                    // the loop's page: nothing of it is used after this.
                    m_page_view->SetFocusIgnoringChildren();
                    break;
                }

    std::vector<std::string> changed;
    for (const std::string& section : sections) {
        const bool was = section_folded(page, section);
        wxGetApp().fold_settings_section(fold_kind(), page, section, folded);
        if (m_fold_visit.opens(page, section))
            m_fold_visit.end();
        if (section_folded(page, section) != was)
            changed.push_back(section);
    }
    if (changed.empty() || !shown_here())
        return;

    ConfigOptionsGroupShp anchor;
    for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
        if (!clicked.empty() && group->view_key == clicked && group->stb != nullptr && group->stb->IsShown())
            anchor = group;

    const wxWindowUpdateLocker freeze(m_page_view);
    SettingsFoldScroll         scroll;
    int                        unit_x = 0, column = 0;
    m_page_view->GetScrollPixelsPerUnit(&unit_x, &scroll.unit);
    m_page_view->GetViewStart(&column, &scroll.row);
    if (anchor)
        scroll.title_before = top_on_page(*m_page_view, *anchor->stb, scroll.row * scroll.unit);

    show_changed_folds(changed);

    if (!anchor)
        return;
    int column_now = 0, row_now = 0;
    m_page_view->GetViewStart(&column_now, &row_now);
    scroll.title_after = top_on_page(*m_page_view, *anchor->stb, row_now * scroll.unit);
    scroll.page_height = m_page_view->GetVirtualSize().y;
    scroll.view_height = m_page_view->GetClientSize().y;
    if (!folded)
        scroll.show_to = scroll.title_after + std::min(anchor->sizer->GetSize().y, FromDIP(120));
    if (const int row = settings_fold_scroll_row(scroll); row != row_now)
        m_page_view->Scroll(-1, row);
}

void Tab::show_changed_folds(const std::vector<std::string>& sections)
{
    // All of a section that opens first; the page's own rules then hide what the view or another setting hides.
    for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
        if (names_section(sections, group->view_key) && !group->is_folded() && group->sizer != nullptr && group->stb != nullptr && group->stb->IsShown())
            group->Show(true);
    m_active_page->update_visibility(view_filter(), true);
    update_optional_rows();
    m_page_view->GetParent()->Layout();
}

void Tab::open_section_of(const std::string& opt_key)
{
    if (m_active_page == nullptr)
        return;
    const std::string page = m_active_page->view_key;

    std::vector<std::string> folded;
    for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups)
        if (group->is_folded())
            folded.push_back(group->view_key);

    const std::string base = SettingsViewKeys::base_key(opt_key);
    const auto        find = [this](const auto& is_it) -> const ConfigOptionsGroup* {
        for (const ConfigOptionsGroupShp& group : m_active_page->m_optgroups) {
            for (const auto& option : group->opt_map())
                if (is_it(option.first))
                    return group.get();
            for (const Line& line : group->get_lines())
                for (const std::string& id : line_option_ids(line))
                    if (is_it(id))
                        return group.get();
        }
        return nullptr;
    };
    const ConfigOptionsGroup* group = find([&opt_key](const std::string& id) { return id == opt_key; });
    if (group == nullptr)
        group = find([&base](const std::string& id) { return SettingsViewKeys::base_key(id) == base; });

    m_fold_visit.end();
    if (group != nullptr && wxGetApp().settings_folds().folded(fold_kind(), page, group->view_key))
        m_fold_visit.open(page, group->view_key);

    std::vector<std::string> changed;
    for (const ConfigOptionsGroupShp& g : m_active_page->m_optgroups)
        if (g->is_folded() != names_section(folded, g->view_key))
            changed.push_back(g->view_key);
    if (changed.empty() || !page_shown(*m_active_page))
        return;
    const wxWindowUpdateLocker freeze(m_page_view);
    show_changed_folds(changed);
}

}} // namespace Slic3r::GUI
