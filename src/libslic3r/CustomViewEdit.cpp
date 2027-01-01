#include "CustomViewEdit.hpp"

#include <algorithm>
#include <map>
#include <utility>

namespace Slic3r {

using Tick = CustomViewEditor::Tick;

const std::vector<CustomViewCatalogue::Page> &CustomViewCatalogue::pages(CustomViewKind kind) const
{
    static const std::vector<Page> none;
    switch (kind) {
    case CustomViewKind::Process: return process;
    case CustomViewKind::Filament: return filament;
    case CustomViewKind::Printer: return printer;
    case CustomViewKind::None: break;
    }
    return none;
}

CustomViewEditor::CustomViewEditor(CustomViewCatalogue catalogue, CustomViewLayout layout, bool developer_mode, bool bbl_printer)
    : m_catalogue(std::move(catalogue)), m_layout(std::move(layout)), m_developer_mode(developer_mode), m_bbl_printer(bbl_printer)
{}

ViewFilter CustomViewEditor::filter(CustomViewKind kind, size_t page, size_t section) const
{
    const CustomViewCatalogue::Page &p = m_catalogue.pages(kind)[page];
    ViewFilter out;
    out.level            = effective_level(m_layout.base, m_developer_mode);
    out.view             = m_layout.base == ViewChoice::Bambu ? SettingsView::Bambu : SettingsView::Default;
    out.bbl_printer      = m_bbl_printer;
    out.custom           = m_layout.sets(kind);
    out.container_hidden = out.custom->page_hidden(p.key) || out.custom->section_hidden(p.key, p.sections[section].key);
    return out;
}

bool CustomViewEditor::base_shows(const CustomViewCatalogue::Row &row) const
{
    ViewFilter base;
    base.level       = effective_level(m_layout.base, m_developer_mode);
    base.view        = m_layout.base == ViewChoice::Bambu ? SettingsView::Bambu : SettingsView::Default;
    base.bbl_printer = m_bbl_printer;
    return shown(line_show(base, row.ids, row.mode));
}

// Shown as far as the row itself goes, whatever its section and page.
bool CustomViewEditor::wanted(CustomViewKind kind, const CustomViewCatalogue::Row &row) const
{
    const CustomViewSets &sets = *m_layout.sets(kind);
    return sets.hidden_keys.count(row.key()) == 0 && (sets.shown_keys.count(row.key()) != 0 || base_shows(row));
}

bool CustomViewEditor::row_ticked(CustomViewKind kind, size_t page, size_t section, size_t row) const
{
    const CustomViewCatalogue::Row &r = m_catalogue.pages(kind)[page].sections[section].rows[row];
    return shown(line_show(filter(kind, page, section), r.ids, r.mode));
}

bool CustomViewEditor::row_hidden_by_user(CustomViewKind kind, size_t page, size_t section, size_t row) const
{
    const CustomViewCatalogue::Row &r = m_catalogue.pages(kind)[page].sections[section].rows[row];
    return line_hidden_by_user(filter(kind, page, section), r.ids, r.mode);
}

int CustomViewEditor::hidden_on_page(CustomViewKind kind, size_t page) const
{
    int         count    = 0;
    const auto &sections = m_catalogue.pages(kind)[page].sections;
    for (size_t s = 0; s < sections.size(); ++s)
        for (size_t r = 0; r < sections[s].rows.size(); ++r)
            count += row_hidden_by_user(kind, page, s, r) ? 1 : 0;
    return count;
}

Tick CustomViewEditor::section_tick(CustomViewKind kind, size_t page, size_t section) const
{
    const ViewFilter here = filter(kind, page, section);
    if (here.container_hidden)
        return Tick::Off;
    const auto &rows = m_catalogue.pages(kind)[page].sections[section].rows;
    size_t      on   = 0;
    for (const CustomViewCatalogue::Row &row : rows)
        on += shown(line_show(here, row.ids, row.mode)) ? 1 : 0;
    return on == rows.size() ? Tick::On : on == 0 ? Tick::Off : Tick::Part;
}

Tick CustomViewEditor::page_tick(CustomViewKind kind, size_t page) const
{
    const CustomViewCatalogue::Page &p = m_catalogue.pages(kind)[page];
    if (m_layout.sets(kind)->page_hidden(p.key))
        return Tick::Off;
    size_t on = 0, off = 0;
    for (size_t s = 0; s < p.sections.size(); ++s) {
        const Tick tick = section_tick(kind, page, s);
        on += tick == Tick::On ? 1 : 0;
        off += tick == Tick::Off ? 1 : 0;
    }
    return on == p.sections.size() ? Tick::On : off == p.sections.size() ? Tick::Off : Tick::Part;
}

bool CustomViewEditor::a_page_is_left(CustomViewKind kind) const
{
    const auto &pages = m_catalogue.pages(kind);
    for (size_t p = 0; p < pages.size(); ++p)
        // A page without sections here belongs to other tabs (the objects' "Frequent").
        if (!pages[p].sections.empty() && page_tick(kind, p) != Tick::Off)
            return true;
    return false;
}

bool CustomViewEditor::change(CustomViewKind kind, const std::function<void()> &what)
{
    const CustomViewLayout before = m_layout;
    what();
    if (m_layout == before)
        return true;
    if (kind != CustomViewKind::None && !a_page_is_left(kind)) {
        m_layout = before;
        return false;
    }
    m_undo.push_back(before);
    m_redo.clear();
    return true;
}

void CustomViewEditor::show_row(CustomViewKind kind, const CustomViewCatalogue::Row &row)
{
    m_layout.sets(kind)->show_key(row.key(), base_shows(row));
}

void CustomViewEditor::open_page(CustomViewKind kind, size_t page)
{
    CustomViewSets                  &sets = *m_layout.sets(kind);
    const CustomViewCatalogue::Page &p    = m_catalogue.pages(kind)[page];
    if (!sets.page_hidden(p.key))
        return;
    sets.hide_page(p.key, false);
    for (const CustomViewCatalogue::Section &section : p.sections)
        sets.hide_section(p.key, section.key);
}

void CustomViewEditor::open_section(CustomViewKind kind, size_t page, size_t section)
{
    open_page(kind, page);
    CustomViewSets                     &sets = *m_layout.sets(kind);
    const CustomViewCatalogue::Page    &p    = m_catalogue.pages(kind)[page];
    const CustomViewCatalogue::Section &s    = p.sections[section];
    if (!sets.section_hidden(p.key, s.key))
        return;
    sets.hide_section(p.key, s.key, false);
    for (const CustomViewCatalogue::Row &row : s.rows)
        if (wanted(kind, row))
            sets.hide_key(row.key());
}

// all: every setting of it, those the base hides too.
void CustomViewEditor::tick_section(CustomViewKind kind, size_t page, size_t section, bool all)
{
    const CustomViewCatalogue::Page &p = m_catalogue.pages(kind)[page];
    m_layout.sets(kind)->hide_section(p.key, p.sections[section].key, false);
    if (all || section_tick(kind, page, section) == Tick::Off)
        for (const CustomViewCatalogue::Row &row : p.sections[section].rows)
            show_row(kind, row);
}

bool CustomViewEditor::click_page(CustomViewKind kind, size_t page)
{
    return change(kind, [&]() {
        const CustomViewCatalogue::Page &p      = m_catalogue.pages(kind)[page];
        CustomViewSets                  &sets   = *m_layout.sets(kind);
        const Tick                       before = page_tick(kind, page);
        if (before == Tick::On) {
            sets.hide_page(p.key);
            return;
        }
        sets.hide_page(p.key, false);
        if (before == Tick::Part || page_tick(kind, page) == Tick::Off)
            for (size_t s = 0; s < p.sections.size(); ++s)
                tick_section(kind, page, s, true);
    });
}

bool CustomViewEditor::click_section(CustomViewKind kind, size_t page, size_t section)
{
    return change(kind, [&]() {
        const CustomViewCatalogue::Page &p      = m_catalogue.pages(kind)[page];
        const Tick                       before = section_tick(kind, page, section);
        if (before == Tick::On) {
            m_layout.sets(kind)->hide_section(p.key, p.sections[section].key);
            return;
        }
        open_page(kind, page);
        tick_section(kind, page, section, before == Tick::Part);
    });
}

bool CustomViewEditor::click_row(CustomViewKind kind, size_t page, size_t section, size_t row)
{
    return change(kind, [&]() {
        const CustomViewCatalogue::Row &r    = m_catalogue.pages(kind)[page].sections[section].rows[row];
        CustomViewSets                 &sets = *m_layout.sets(kind);
        if (!row_ticked(kind, page, section, row)) {
            open_section(kind, page, section);
            show_row(kind, r);
        } else if (base_shows(r))
            sets.hide_key(r.key());
        else
            sets.shown_keys.erase(r.key()); // ticked on top of the base: back to the base
    });
}

bool CustomViewEditor::set_shown(CustomViewKind kind, int page, int section, int row, bool on)
{
    if (row >= 0)
        return row_ticked(kind, page, section, row) == on || click_row(kind, page, section, row);
    if (on)
        return section >= 0 ? section_tick(kind, page, section) != Tick::Off || click_section(kind, page, section) :
                              page_tick(kind, page) != Tick::Off || click_page(kind, page);
    return change(kind, [&]() {
        const CustomViewCatalogue::Page &p    = m_catalogue.pages(kind)[page];
        CustomViewSets                  &sets = *m_layout.sets(kind);
        if (section >= 0)
            sets.hide_section(p.key, p.sections[section].key);
        else
            sets.hide_page(p.key);
    });
}

std::vector<std::vector<CustomViewEditor::Place>> CustomViewEditor::frequent() const
{
    std::map<std::string, Place> places;
    const auto                  &pages = m_catalogue.process;
    for (size_t p = 0; p < pages.size(); ++p)
        for (size_t s = 0; s < pages[p].sections.size(); ++s)
            for (size_t r = 0; r < pages[p].sections[s].rows.size(); ++r)
                if (const CustomViewCatalogue::Row &row = pages[p].sections[s].rows[r]; row.can_copy)
                    places.emplace(row.key(), Place{ p, s, r });
    std::vector<std::vector<Place>> out;
    for (const FrequentSection &section : frequent_list()) {
        out.emplace_back();
        for (const std::string &key : section.keys)
            if (const auto it = places.find(key); it != places.end())
                out.back().push_back(it->second);
    }
    return out;
}

void CustomViewEditor::set_frequent(const std::string &key, bool on)
{
    change(CustomViewKind::None, [&]() { m_layout.process.set_frequent(key, on); });
}

void CustomViewEditor::place_frequent(const std::string &key, const std::string &id)
{
    change(CustomViewKind::None, [&]() { m_layout.process.place_frequent(key, id); });
}

CustomViewSets CustomViewEditor::frequent_moved(const std::string &key, bool up) const
{
    CustomViewSets sets = m_layout.process;
    const int      at   = sets.frequent_section_of(key);
    if (at < 0)
        return sets;
    // Past the next row there is to see.
    std::vector<std::string> keys;
    const std::vector<Place> shown = frequent()[at];
    for (const Place &place : shown)
        keys.push_back(m_catalogue.process[place.page].sections[place.section].rows[place.row].key());
    const auto it   = std::find(keys.begin(), keys.end(), key);
    const int  next = up ? at - 1 : at + 1;
    if (it == keys.end())
        return sets;
    if (up ? it != keys.begin() : it + 1 != keys.end())
        sets.swap_frequent(key, up ? *(it - 1) : *(it + 1));
    else if (next >= 0 && next < int(frequent_list().size()))
        sets.place_frequent(key, frequent_list()[next].id, !up);
    return sets;
}

void CustomViewEditor::move_frequent(const std::string &key, bool up)
{
    change(CustomViewKind::None, [&]() { m_layout.process = frequent_moved(key, up); });
}

std::string CustomViewEditor::new_frequent_section(const std::string &name, const std::string &key)
{
    std::string id;
    change(CustomViewKind::None, [&]() {
        id = m_layout.process.add_frequent_section(name);
        if (!id.empty() && !key.empty())
            m_layout.process.place_frequent(key, id);
    });
    return id;
}

std::vector<std::string> CustomViewEditor::rows_for_frequent(size_t page, size_t section) const
{
    std::vector<std::string> keys;
    for (const CustomViewCatalogue::Row &row : m_catalogue.process[page].sections[section].rows)
        if (row.can_copy && wanted(CustomViewKind::Process, row))
            keys.push_back(row.key());
    return keys;
}

bool CustomViewEditor::can_add_to_frequent(size_t page, size_t section) const
{
    CustomViewSets sets = m_layout.process;
    sets.add_frequent_section(m_catalogue.process[page].key, m_catalogue.process[page].sections[section].key, rows_for_frequent(page, section));
    return sets != m_layout.process;
}

std::string CustomViewEditor::add_to_frequent(size_t page, size_t section)
{
    std::string id;
    change(CustomViewKind::None, [&]() {
        id = m_layout.process.add_frequent_section(m_catalogue.process[page].key, m_catalogue.process[page].sections[section].key,
                                                   rows_for_frequent(page, section));
    });
    return id;
}

bool CustomViewEditor::rename_frequent_section(const std::string &id, const std::string &name)
{
    bool done = false;
    change(CustomViewKind::None, [&]() { done = m_layout.process.rename_frequent_section(id, name); });
    return done;
}

void CustomViewEditor::remove_frequent_section(const std::string &id)
{
    change(CustomViewKind::None, [&]() { m_layout.process.remove_frequent_section(id); });
}

void CustomViewEditor::move_frequent_section(const std::string &id, bool up)
{
    change(CustomViewKind::None, [&]() { m_layout.process.move_frequent_section(id, up); });
}

void CustomViewEditor::set_base(ViewChoice base)
{
    change(CustomViewKind::None, [&]() { m_layout.base = base == ViewChoice::Custom ? ViewChoice::Advanced : base; });
}

void CustomViewEditor::reset_page(CustomViewKind kind, size_t page)
{
    change(CustomViewKind::None, [&]() {
        const CustomViewCatalogue::Page &p    = m_catalogue.pages(kind)[page];
        CustomViewSets                  &sets = *m_layout.sets(kind);
        sets.hidden_pages.erase(p.key);
        sets.hidden_sections.erase(p.key);
        if (p.key == CustomViewSets::frequent_page)
            sets.frequent.reset();
        for (const CustomViewCatalogue::Section &section : p.sections)
            for (const CustomViewCatalogue::Row &row : section.rows) {
                sets.hidden_keys.erase(row.key());
                sets.shown_keys.erase(row.key());
            }
    });
}

void CustomViewEditor::reset_all()
{
    change(CustomViewKind::None, [&]() {
        const ViewChoice base = m_layout.base;
        m_layout              = {};
        m_layout.base         = base;
    });
}

void CustomViewEditor::replace(const CustomViewLayout &layout)
{
    change(CustomViewKind::None, [&]() { m_layout = layout; });
}

void CustomViewEditor::undo()
{
    if (m_undo.empty())
        return;
    m_redo.push_back(std::exchange(m_layout, m_undo.back()));
    m_undo.pop_back();
}

void CustomViewEditor::redo()
{
    if (m_redo.empty())
        return;
    m_undo.push_back(std::exchange(m_layout, m_redo.back()));
    m_redo.pop_back();
}

} // namespace Slic3r
