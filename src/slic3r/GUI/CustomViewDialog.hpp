#ifndef slic3r_GUI_CustomViewDialog_hpp_
#define slic3r_GUI_CustomViewDialog_hpp_

// The "Customize view" window: what the Custom settings view shows, as a tree of pages, sections and settings with
// check boxes. It works on a copy of the layout (libslic3r/CustomViewEdit.hpp); Apply and OK hand it to
// GUI_App::apply_custom_view().

#include "AgentRegions.hpp"
#include "GUI_Utils.hpp"
#include "wxExtensions.hpp"

#include "libslic3r/CustomViewEdit.hpp"

#include <wx/vlbox.h>

#include <map>
#include <memory>
#include <string>
#include <vector>

class Button;
class ComboBox;
class Label;
class TextInput;
class wxMenu;

namespace Slic3r { namespace GUI {

class SegmentedToggle;
class Tab;

// What a catalogue's pages, sections and settings are called, in the same places as in it.
struct CustomViewNames
{
    struct Section
    {
        wxString              title;
        std::vector<wxString> rows;
        std::vector<bool>     changed; // the setting's value is changed or not saved now: hidden, it shows anyway
    };
    struct Page
    {
        wxString             title;
        std::vector<Section> sections;
    };
    std::map<CustomViewKind, std::vector<Page>> pages;
};

// The settings tabs as a catalogue: what the window lists and the automation's view_set takes. `names` in the user's
// language, in the same places.
CustomViewCatalogue read_custom_view_catalogue(CustomViewNames& names);

// A section of the "Frequent" page as it is shown; "No section" for the settings without one.
wxString    frequent_section_title(const FrequentSection& section);
// Asks for its name, a new one's when `now` is empty. Empty when cancelled or left as it was.
std::string ask_frequent_section_name(wxWindow* parent, const wxString& now);

class CustomViewTree : public wxVListBox, public HasAgentRegions
{
public:
    CustomViewTree(wxWindow* parent, CustomViewEditor& editor, const CustomViewNames& names);

    void show_kind(CustomViewKind kind);
    CustomViewKind kind() const { return m_kind; }
    void set_filter(const wxString& text);
    // The layout changed.
    void update();
    // Opens the page and selects it.
    void go_to_page(const std::string& key);
    // The page the selected row is of; -1 for none.
    int  selected_page() const;
    // The "Frequent" page: what can be done with the setting or section selected, here or on its own page.
    struct FrequentActions
    {
        wxString toggle; // adds or removes it
        bool     can_toggle = false, up = false, down = false, rename = false;
    };
    FrequentActions frequent_actions() const;
    void            toggle_frequent();
    void            move_frequent(bool up);
    void            rename_section();
    void            new_section();
    void rescale();

    // After a click on a box: false when it was refused (no page would be left).
    std::function<void(bool)> on_click;

    std::vector<AgentRegion> agent_regions() const override;

protected:
    void    OnDrawItem(wxDC& dc, const wxRect& rect, size_t n) const override;
    void    OnDrawBackground(wxDC& dc, const wxRect& rect, size_t n) const override;
    wxCoord OnMeasureItem(size_t n) const override;

private:
    struct Item
    {
        // On "Frequent" the places in m_frequent, without a section for the settings that have none.
        int page = -1, section = -1, row = -1;
        int depth() const { return (section >= 0 ? 1 : 0) + (row >= 0 ? 1 : 0); }
        bool operator==(const Item& o) const { return page == o.page && section == o.section && row == o.row; }
    };

    void                       rebuild();
    // The setting as a row of its own page.
    Item                       own_row(const Item& item) const;
    bool                       is_frequent_page(int page) const;
    Item                       selected() const;
    // The setting selected, here or on its own page; empty for another row or one that cannot be added.
    std::string                selected_setting() const;
    // The section of "Frequent" selected, itself and not a setting of it; its id, empty for none.
    std::string                selected_frequent_section() const;
    // Selects a row, in an open page and section.
    void                       select(const Item& item);
    void                       select_on_frequent(const std::string& key_or_id);
    void                       append_places(wxMenu& menu, int first, const std::string& key) const;
    void                       pick_place(int place, const std::string& key);
    std::pair<int, std::string> open_key(const Item& item) const;
    void                       show_menu(wxMouseEvent& event);
    CustomViewEditor::Tick     tick_of(const Item& item) const;
    wxString                   name_of(const Item& item) const;
    wxString                   note_of(const Item& item) const;
    bool                       can_open(const Item& item) const;
    bool                       is_open(const Item& item) const;
    void                       set_open(const Item& item, bool open);
    void                       click(const Item& item);
    wxRect                     box_rect(const wxRect& row, const Item& item) const;
    wxRect                     arrow_rect(const wxRect& row, const Item& item) const;
    void                       on_key(wxKeyEvent& event);
    void                       on_left_down(wxMouseEvent& event);

    CustomViewEditor&                                  m_editor;
    const CustomViewNames&                             m_names;
    CustomViewKind                                     m_kind = CustomViewKind::Process;
    std::vector<Item>                                  m_items; // the rows on show
    FrequentPage                                       m_frequent_list; // as in m_items
    std::vector<std::vector<CustomViewEditor::Place>>  m_frequent;      // its rows
    std::map<CustomViewKind, std::map<std::pair<int, std::string>, bool>> m_open; // (page, section's key, id or "")
    wxString                                           m_filter;
    ScalableBitmap                                     m_box_on, m_box_part, m_box_off;
};

class CustomViewDialog : public DPIDialog
{
public:
    // Opens at a page of a kind of settings, the first ones when empty or None.
    CustomViewDialog(wxWindow* parent, CustomViewKind kind, const std::string& page);

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void apply();
    void refresh();
    void update_frequent_buttons();
    void import_layout();
    void export_layout();
    void on_char_hook(wxKeyEvent& event);

    CustomViewNames                   m_names;
    std::unique_ptr<CustomViewEditor> m_editor;
    std::vector<CustomViewKind>       m_kinds;

    ComboBox*        m_base    = nullptr;
    TextInput*       m_filter  = nullptr;
    Button*          m_undo    = nullptr;
    Button*          m_redo    = nullptr;
    SegmentedToggle* m_kind    = nullptr;
    CustomViewTree*  m_tree    = nullptr;
    Label*           m_message = nullptr;
    Button*          m_reset_page = nullptr;
    Button*          m_frequent   = nullptr; // adds or removes
    Button*          m_up         = nullptr;
    Button*          m_down       = nullptr;
    Button*          m_rename     = nullptr;
    Button*          m_new        = nullptr;
};

// Opens the window over the top-level window of `from`.
void show_custom_view_dialog(wxWindow* from, CustomViewKind kind = CustomViewKind::None, const std::string& page = std::string());

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_CustomViewDialog_hpp_
