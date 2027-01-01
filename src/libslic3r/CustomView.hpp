#ifndef slic3r_CustomView_hpp_
#define slic3r_CustomView_hpp_

// The "Custom" settings view: a base view (Basic, Advanced or Bambu) less the pages, sections and settings the
// user hid, plus the settings they ticked although the base hides them. SettingsView.hpp's line_show() asks the
// sets below; this file holds them and their file, custom_view.json in the data folder:
//
//   { "version": 1, "active": "default",
//     "layouts": { "default": { "base": "advanced",
//       "process": { "hidden_pages": ["Others"],
//                    "sections":     { "Quality": { "hidden": ["Ironing"] } },
//                    "hidden_keys":  ["seam_gap"],
//                    "shown_keys":   [],
//                    "frequent":     ["layer_height", "wall_loops"],
//                    "frequent_sections": [{ "id": "4f09c2d1", "name": "My walls", "settings": ["wall_generator"] },
//                                          { "id": "b71e6a30", "page": "Quality", "section": "Seam", "settings": ["seam_gap"] }] },
//       "filament": {}, "printer": {} } } }
//
// Pages and sections are named by their English title in the source, all extruder pages together "extruder", a
// section without a title "#1", "#2" ... in its page; a settings row by the key of its first setting, without
// "#index". The object, part and layer tabs use the process part. A setting is stored per kind and not under its
// page, so it stays hidden when a later version moves it.
//
// "frequent" (process only) is the user's own list for the "Frequent" page, in its order. Without it that page is the
// one the other views have: four settings, on the object, part and layer tabs only. "frequent_sections" are its sections,
// after the settings without one: the user's own by "name", one added from another page by where it is from until it is
// renamed. The "id" tells two of the same name apart.
//
// The order of pages, sections and rows ("page_order", "order", "line_order") and further layouts may come later:
// whatever this version does not know stays in the file as it is. The file never goes into a project or preset.
//
// Free of windows and of the app: tests/libslic3r/test_custom_view.cpp.

#include "SettingsView.hpp"

#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

// Which part of a layout a settings tab uses. None: plates and resin tabs show the base view.
enum class CustomViewKind { None, Process, Filament, Printer };

// A section of the "Frequent" page.
struct FrequentSection
{
    std::string              id;            // names its fold; never used again for another one
    std::string              name;          // the user's text; empty: the title of `section`
    std::string              page, section; // where it was added from, by their names in the file; empty for the user's own
    std::vector<std::string> keys;          // rows by their first setting

    bool operator==(const FrequentSection &o) const
    {
        return id == o.id && name == o.name && page == o.page && section == o.section && keys == o.keys;
    }
    bool operator!=(const FrequentSection &o) const { return !(*this == o); }
};
// The first one is the settings without a section and has neither id nor name. A setting is there once.
using FrequentPage = std::vector<FrequentSection>;

// A name as the user typed it (or a file has it) on one line, without spaces around it, cut to max_frequent_name
// characters. Empty: no name.
constexpr size_t max_frequent_name = 60;
std::string      clean_frequent_name(const std::string &text);

struct CustomViewSets
{
    std::set<std::string>                        hidden_pages;
    std::map<std::string, std::set<std::string>> hidden_sections; // page -> sections, no empty entries
    std::set<std::string>                        hidden_keys;
    std::set<std::string>                        shown_keys;      // shown although the base hides them
    std::optional<FrequentPage>                  frequent;        // the "Frequent" page once the user changed it

    // Nothing hidden or ticked.
    bool empty() const { return hidden_pages.empty() && hidden_sections.empty() && hidden_keys.empty() && shown_keys.empty(); }
    bool page_hidden(const std::string &page) const { return hidden_pages.count(page) != 0; }
    bool section_hidden(const std::string &page, const std::string &section) const;

    void hide_page(const std::string &page, bool hide = true);
    void hide_section(const std::string &page, const std::string &section, bool hide = true);
    // A row by its first setting. Showing one the base hides ticks it.
    void hide_key(const std::string &key);
    void show_key(const std::string &key, bool base_shows);

    // The view_key of the page, and its settings while the user has not changed them.
    static constexpr const char *frequent_page = "Frequent";
    static const FrequentPage   &default_frequent();
    const FrequentPage          &frequent_list() const { return frequent ? *frequent : default_frequent(); }
    // The place in the list of the section a row is in, or of a section; -1: there is none.
    int                          frequent_section_of(const std::string &key) const;
    int                          frequent_section(const std::string &id) const;
    bool                         on_frequent(const std::string &key) const { return frequent_section_of(key) >= 0; }
    // Adds the row at the end of the settings without a section, or removes it.
    void                         set_frequent(const std::string &key, bool on);
    // Adds the row at the end of a section or moves it there (`first`: to its start). Nothing for an unknown id; the
    // settings without a section have an empty one.
    void                         place_frequent(const std::string &key, const std::string &id, bool first = false);
    // Two rows of a section change places.
    void                         swap_frequent(const std::string &a, const std::string &b);
    // An empty section at the end. Its id; empty when the name is.
    std::string                  add_frequent_section(const std::string &name);
    // A section of another page with these rows; those on "Frequent" already move there. One that was added before gets
    // the rows it does not have. Its id; empty without rows.
    std::string                  add_frequent_section(const std::string &page, const std::string &section, const std::vector<std::string> &keys);
    // False when the name is empty.
    bool                         rename_frequent_section(const std::string &id, const std::string &name);
    // With its settings.
    void                         remove_frequent_section(const std::string &id);
    bool                         can_move_frequent_section(const std::string &id, bool up) const;
    void                         move_frequent_section(const std::string &id, bool up);

    bool operator==(const CustomViewSets &o) const
    {
        return hidden_pages == o.hidden_pages && hidden_sections == o.hidden_sections && hidden_keys == o.hidden_keys &&
               shown_keys == o.shown_keys && frequent == o.frequent;
    }
    bool operator!=(const CustomViewSets &o) const { return !(*this == o); }
};

// What the "Frequent" page of a tab lists: `sets` as ViewFilter::custom, nullptr in the other views; `items` for the
// object, part and layer tabs, not the Process tab. Empty: no page.
FrequentPage frequent_page_rows(const CustomViewSets *sets, bool items);

struct CustomViewLayout
{
    ViewChoice     base = ViewChoice::Advanced; // never Custom
    CustomViewSets process, filament, printer;

    // nullptr for None.
    const CustomViewSets *sets(CustomViewKind kind) const;
    CustomViewSets       *sets(CustomViewKind kind) { return const_cast<CustomViewSets *>(static_cast<const CustomViewLayout *>(this)->sets(kind)); }

    bool operator==(const CustomViewLayout &o) const
    {
        return base == o.base && process == o.process && filament == o.filament && printer == o.printer;
    }
    bool operator!=(const CustomViewLayout &o) const { return !(*this == o); }
};

namespace CustomViewFile {

constexpr int    version  = 1;
constexpr size_t max_size = 1024 * 1024; // a layout that names every setting is far below

struct Content
{
    bool             ok      = false; // a layout file; `layout` is the default one when not
    bool             present = false; // it holds a layout: a file with none is no use to import
    int              version = 0;
    CustomViewLayout layout;
};

// Reads what this version understands; a value of another type counts as absent. Settings renamed since the file
// was written come out under their present key, unknown ones as they are.
Content parse(const std::string &text);
// `layout` as a file. Everything else in `previous` (the text the layout was read from, may be empty) stays: unknown
// members, other layouts, a newer version number, and members whose content does not change.
std::string serialize(const CustomViewLayout &layout, const std::string &previous);
// The present key of a setting that was renamed, `key` itself when it exists or nothing is known of it.
std::string present_key(const std::string &key);

enum class ImportError { None, Unreadable, NoLayout };
// A layout out of a file somebody else may have made: only what parse() understands of it is taken.
ImportError import_file(const std::string &path, Content &content);
// `layout` alone in a file of its own.
bool        export_file(const std::string &path, const CustomViewLayout &layout, std::string *error = nullptr);

} // namespace CustomViewFile

// The layout in use and its file. UI thread only.
class CustomViewStore
{
public:
    enum class State {
        Missing,    // no file yet
        Read,       // the file's layout is in use
        Damaged,    // not a layout file: the default layout is in use
        Unreadable, // it is there and could not be read
    };

    // Names the file and reads it.
    void open(const std::string &path);
    // Reads the file again (a second EdgeSlicer may have written it). True when the layout changed. The layout in use
    // stays when the file is gone or broken meanwhile, and when it holds a change that could not be written.
    bool refresh();

    State                   state() const { return m_state; }
    const CustomViewLayout &layout() const { return m_layout; }
    int                     file_version() const { return m_version; }
    // A layout exists: from the file, or made since.
    bool                    has_layout() const { return m_has_layout; }

    // Changes the layout, on top of what the file holds now, and writes the file. The layout is changed in any case;
    // false with a message when the file was not written.
    // A damaged file is renamed to "<file>.bad" first and one that cannot be read is left alone. The file of a newer
    // version is copied to "custom_view.v<version>.json" before the first change. `backup`: the file as it was goes to
    // backup_path().
    bool update(const std::function<void(CustomViewLayout &)> &change, std::string *error = nullptr, bool backup = false);
    // Beside the file: "custom_view.bak.json".
    std::string backup_path() const;
    // Where a damaged file went since the last call, empty when none did.
    std::string take_damaged_copy() { return std::exchange(m_damaged_copy, std::string()); }

private:
    void        read();
    bool        put_damaged_aside(std::string &error);
    std::string beside(const std::string &suffix) const;

    std::string      m_path;
    std::string      m_damaged_copy;
    std::string      m_text; // the file as read or written last
    CustomViewLayout m_layout;
    State            m_state      = State::Missing;
    int              m_version    = 0;
    bool             m_has_layout = false;
    bool             m_changed    = false; // the layout differs from the file: it could not be written
};

} // namespace Slic3r

#endif // slic3r_CustomView_hpp_
