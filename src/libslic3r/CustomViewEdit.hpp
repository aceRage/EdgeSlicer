#ifndef slic3r_CustomViewEdit_hpp_
#define slic3r_CustomViewEdit_hpp_

// What the "Customize view" window does to a layout: ticks per page, section and setting, with undo. The window lists
// the settings from a catalogue the GUI makes of its tabs; nothing here needs a window (tests/libslic3r/
// test_custom_view_edit.cpp).
//
// A tick is what the Custom view shows of an unchanged setting. Hiding a section or page keeps what was hidden inside
// it, so ticking it again brings that back; a second click on a partly ticked one ticks all of it.

#include "CustomView.hpp"

#include <functional>
#include <string>
#include <vector>

namespace Slic3r {

struct CustomViewCatalogue
{
    struct Row
    {
        std::vector<std::string> ids; // the option ids of the line, the first one names it
        ConfigOptionMode         mode = comSimple;
        bool                     can_copy = true; // to the "Frequent" page
        std::string key() const { return ids.empty() ? std::string() : SettingsViewKeys::base_key(ids.front()); }
    };
    struct Section
    {
        std::string      key;
        std::vector<Row> rows; // none: notes and buttons only
    };
    struct Page
    {
        std::string          key;
        std::vector<Section> sections; // none: the page can only be ticked as a whole
    };
    std::vector<Page> process, filament, printer;

    const std::vector<Page> &pages(CustomViewKind kind) const;
};

class CustomViewEditor
{
public:
    enum class Tick { Off, Part, On };

    CustomViewEditor(CustomViewCatalogue catalogue, CustomViewLayout layout, bool developer_mode, bool bbl_printer);

    const CustomViewLayout    &layout() const { return m_layout; }
    const CustomViewCatalogue &catalogue() const { return m_catalogue; }

    Tick page_tick(CustomViewKind kind, size_t page) const;
    Tick section_tick(CustomViewKind kind, size_t page, size_t section) const;
    bool row_ticked(CustomViewKind kind, size_t page, size_t section, size_t row) const;
    // Not ticked because of the user, not of the base: the setting shows once it is changed.
    bool row_hidden_by_user(CustomViewKind kind, size_t page, size_t section, size_t row) const;
    // Settings of the page the user hid.
    int  hidden_on_page(CustomViewKind kind, size_t page) const;

    // As a click on the box. False: refused, no page of that kind would be left; nothing changed.
    bool click_page(CustomViewKind kind, size_t page);
    bool click_section(CustomViewKind kind, size_t page, size_t section);
    bool click_row(CustomViewKind kind, size_t page, size_t section, size_t row);

    // Not a click but a wish: off hides the page, section or setting, on shows it (all of it, if nothing of it would
    // show). section and row -1: the page, the section. False as above.
    bool set_shown(CustomViewKind kind, int page, int section, int row, bool on);

    // The process settings' "Frequent" page, one of the catalogue without sections: per section of frequent_list() its
    // rows in order, as the places they have on their own pages. Rows the catalogue does not have stay in the layout and
    // are left out here.
    struct Place
    {
        size_t page, section, row;
        bool operator==(const Place &o) const { return page == o.page && section == o.section && row == o.row; }
    };
    std::vector<std::vector<Place>> frequent() const;
    const FrequentPage             &frequent_list() const { return m_layout.process.frequent_list(); }
    bool                            on_frequent(const std::string &key) const { return m_layout.process.on_frequent(key); }
    void                            set_frequent(const std::string &key, bool on);
    void                            place_frequent(const std::string &key, const std::string &id);
    // One place up or down, from the end of a section into the next one; false at the end of the page.
    bool                            can_move_frequent(const std::string &key, bool up) const { return frequent_moved(key, up) != m_layout.process; }
    void                            move_frequent(const std::string &key, bool up);

    // Its sections. A new one's id, empty when the name is no name; `key`: with this row in it.
    std::string new_frequent_section(const std::string &name, const std::string &key = std::string());
    // The rows of a section of another page that go to "Frequent" with it: not those that cannot be copied, nor those the
    // user or the base view hides.
    std::vector<std::string> rows_for_frequent(size_t page, size_t section) const;
    // False when there are none, or all of them are in that section on "Frequent".
    bool        can_add_to_frequent(size_t page, size_t section) const;
    std::string add_to_frequent(size_t page, size_t section);
    bool        rename_frequent_section(const std::string &id, const std::string &name);
    void        remove_frequent_section(const std::string &id);
    void        move_frequent_section(const std::string &id, bool up);

    void set_base(ViewChoice base);
    // The page as its base shows it.
    void reset_page(CustomViewKind kind, size_t page);
    // Nothing hidden and nothing added, "Frequent" as it was; the base stays.
    void reset_all();
    // Another layout in one step (an import).
    void replace(const CustomViewLayout &layout);

    bool can_undo() const { return !m_undo.empty(); }
    bool can_redo() const { return !m_redo.empty(); }
    void undo();
    void redo();

private:
    ViewFilter filter(CustomViewKind kind, size_t page, size_t section) const;
    bool       base_shows(const CustomViewCatalogue::Row &row) const;
    bool       wanted(CustomViewKind kind, const CustomViewCatalogue::Row &row) const;
    bool       a_page_is_left(CustomViewKind kind) const;
    CustomViewSets frequent_moved(const std::string &key, bool up) const;
    bool       change(CustomViewKind kind, const std::function<void()> &what);
    void       show_row(CustomViewKind kind, const CustomViewCatalogue::Row &row);
    // Turns "the page is hidden" into "all its sections are", and a section into its settings, so that one can be shown.
    void       open_page(CustomViewKind kind, size_t page);
    void       open_section(CustomViewKind kind, size_t page, size_t section);
    void       tick_section(CustomViewKind kind, size_t page, size_t section, bool all);

    const CustomViewCatalogue     m_catalogue;
    CustomViewLayout              m_layout;
    bool                          m_developer_mode;
    bool                          m_bbl_printer;
    std::vector<CustomViewLayout> m_undo, m_redo;
};

} // namespace Slic3r

#endif // slic3r_CustomViewEdit_hpp_
