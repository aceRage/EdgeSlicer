#ifndef slic3r_SettingsFolds_hpp_
#define slic3r_SettingsFolds_hpp_

// Which groups of the settings pages ("Seam", "Precision") the user folded to their title. Kept in the application
// settings under "settings_folds", as a small JSON text that names the folded ones only:
//
//   { "process": { "Quality": ["Precision", "Seam"] }, "filament": {}, "printer": { "extruder": ["Retraction"] } }
//
// Pages and groups go by their English title in the source, as in the Custom settings view's file (CustomView.hpp);
// all extruder pages are "extruder". The plate, object, part and layer tabs show the process pages and share their
// folds. A group without a title cannot be folded. The folds never go into a preset or a project.
//
// Free of windows and of the app: tests/libslic3r/test_settings_folds.cpp.

#include <map>
#include <set>
#include <string>

namespace Slic3r {

enum class SettingsFoldKind { None, Process, Filament, Printer };

class SettingsFolds
{
public:
    static constexpr const char *config_key = "settings_folds";

    // Whether a group has a name to keep its fold under: "#1" stands for a group without a title.
    static bool can_fold(SettingsFoldKind kind, const std::string &page, const std::string &group);

    // Reads the text; anything that is not such a text means that nothing is folded.
    void parse(const std::string &text);
    // The text to keep; empty when there is nothing to say. What this version does not know in it stays.
    const std::string &text() const { return m_text; }

    bool folded(SettingsFoldKind kind, const std::string &page, const std::string &group) const;
    // True when this changed something.
    bool set(SettingsFoldKind kind, const std::string &page, const std::string &group, bool folded);

private:
    void write(const std::string &kind, const std::string &page);

    std::string                                                         m_text;
    std::map<std::string, std::map<std::string, std::set<std::string>>> m_folded; // kind -> page -> groups
};

// One group that a jump to a setting opened: it shows its rows until another page or another setting is opened.
// Not remembered.
class SettingsFoldVisit
{
public:
    void open(const std::string &page, const std::string &group) { m_page = page; m_group = group; }
    void end() { m_page.clear(); m_group.clear(); }
    bool opens(const std::string &page, const std::string &group) const { return !m_group.empty() && m_page == page && m_group == group; }

private:
    std::string m_page, m_group;
};

// Where a page is scrolled to once a group of it was folded or opened. Pixels from the top of the page, before and
// after; the page scrolls in rows of `unit` pixels.
struct SettingsFoldScroll
{
    int unit         = 1;
    int row          = 0; // the first row in view now
    int title_before = 0; // the top of the title that was clicked
    int title_after  = 0;
    int show_to      = 0; // the end of the opened group's first rows, which should come into view; 0: nothing to show
    int page_height  = 0; // after
    int view_height  = 0;
};
// The first row in view then: the title stays where it was in the view, as far as the page is long enough. For an
// opened group the page moves on only as much as its first rows need, and never so far that its title leaves.
int settings_fold_scroll_row(const SettingsFoldScroll &scroll);

} // namespace Slic3r

#endif // slic3r_SettingsFolds_hpp_
