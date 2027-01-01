#ifndef slic3r_SettingsView_hpp_
#define slic3r_SettingsView_hpp_

// Settings views: which option lines the settings tabs show (tests/design_view_modes.md).
//
// The level (ConfigOptionMode) is what it always was: Simple for Basic, Advanced for Advanced, and
// Develop when Preferences > Developer mode is on (Advanced or Bambu view). The "Bambu" view is an
// orthogonal key filter (AppConfig "settings_view" = "bambu"): it shows the options Bambu Studio shows
// with its Advanced switch on (Format/BambuUiKeys.cpp), on EdgeSlicer's own pages, plus any option
// outside that list whose value differs from the system preset it inherits from ("changed"), or that
// the user revealed from search. The view applies in Developer mode too (owner, 2026-11-25): Developer
// mode only raises the level, so our Developer lines show in Advanced, and in Bambu only as exceptions.
//
// The "Custom" view ("settings_view" = "custom", CustomView.hpp) is one of the other three less what the user hid.
// Its base decides the level and the rules above; a setting the user hid shows, with the "Hidden" chip, while its
// value differs from the system preset or is not saved, or when the user opened it from search or a message.
//
// This file is GUI-free: the GUI asks line_show() per option line and keeps the "changed" and
// "revealed" sets; the tests exercise every rule here.

#include "Config.hpp"

#include <set>
#include <string>
#include <vector>

namespace Slic3r {

class PresetCollection;
class Preset;
struct CustomViewSets; // CustomView.hpp

enum class SettingsView { Default, Bambu, Custom };

// AppConfig "settings_view": "bambu" -> Bambu, "custom" -> Custom, anything else (absent, empty, unknown) -> Default.
SettingsView settings_view_from_string(const std::string &value);
// Default -> "" (the key is removed / left absent), Bambu -> "bambu", Custom -> "custom".
std::string  settings_view_to_string(SettingsView view);

// The selector in the sidebar and tab headers (Basic | Advanced | Bambu | Custom). Preferences > Developer mode
// (AppConfig "developer_mode") is a separate flag on top of the chosen view (owner, 2026-11-25): it
// never changes the view and never disables the selector.
enum class ViewChoice { Basic, Advanced, Bambu, Custom };
constexpr int view_choice_count = 4;
// What the selector shows for AppConfig "user_mode" / "settings_view" (either may be absent: "").
// settings_view bambu -> Bambu, custom -> Custom; user_mode advanced -> Advanced; the legacy user_mode "develop" (written
// by builds before this change) -> Advanced; else Basic (absent or unknown reads as simple).
ViewChoice   view_choice(const std::string &user_mode, const std::string &settings_view);
// What choosing a segment writes. settings_view empty = remove the key. Bambu is Bambu Studio's Advanced
// list, so it writes user_mode "advanced" (design D2): an older build without views shows Advanced. Custom
// writes its base's user_mode: an older build, which does not know "custom", shows that level.
struct ViewChoiceConfig
{
    std::string user_mode;
    std::string settings_view;
};
ViewChoiceConfig view_choice_config(ViewChoice choice, ViewChoice custom_base = ViewChoice::Advanced);
// The level the settings show (GUI_App::get_mode()): Basic -> Simple; Advanced and Bambu -> Advanced,
// or Develop with Developer mode on (the Bambu filter then still applies, see line_show()); Custom -> its base's.
ConfigOptionMode effective_level(ViewChoice choice, bool developer_mode, ViewChoice custom_base = ViewChoice::Advanced);
// Migration of builds where Developer mode wrote user_mode "develop": becomes user_mode "advanced"
// with developer_mode on. Returns true when it changed something.
bool         migrate_legacy_developer_user_mode(std::string &user_mode, bool &developer_mode);

struct ViewFilter
{
    ConfigOptionMode level       = comSimple;             // effective level (user_mode + Developer mode)
    SettingsView     view        = SettingsView::Default; // Default or Bambu: settings_view, or Custom's base
    bool             bbl_printer = false;                 // current printer is a Bambu Lab printer (design D15)
    // Base option keys (no "#index") shown in the Bambu view although Bambu Studio does not show them:
    const std::set<std::string> *changed  = nullptr; // differ from the system preset / overridden by the object
    const std::set<std::string> *revealed = nullptr; // revealed from search in this session

    // Custom view: what the user hid and ticked in this kind of tab; nullptr in the other views.
    const CustomViewSets        *custom           = nullptr;
    // Custom view: the page or section of the lines asked about is hidden. Set per section (Page).
    bool                         container_hidden = false;
    // Custom view: the lines of the "Frequent" page. The user picked them there: what hides a setting on its own page
    // does not count.
    bool                         picked           = false;
    // Custom view: base option keys whose value is not saved in the preset.
    const std::set<std::string> *unsaved          = nullptr;

    // The Bambu rules are in force (in Developer mode too; also in a Custom view that starts from Bambu).
    bool bambu() const { return view == SettingsView::Bambu; }
    // The answer depends on a line's settings, not on its level alone.
    bool keyed() const { return bambu() || custom != nullptr; }
};

enum class LineShow {
    Hidden,
    Shown,
    // Shown in the Bambu view although Bambu Studio does not show it (changed or revealed): the line
    // gets the "Not in Bambu Studio" chip.
    ShownNotInBambu,
    // Custom view: the user hid the line, and it shows with the "Hidden" chip because
    ShownHiddenChanged,  // its value differs from the system preset, or the object overrides it
    ShownHiddenUnsaved,  // its value is not saved yet
    ShownHiddenRevealed, // it was opened from search, a message or the page's "Show"
};

namespace SettingsViewKeys {
// "wall_loops#1" -> "wall_loops".
std::string base_key(const std::string &opt_id);
// Our key is on Bambu Studio's Simple + Advanced list, under its own name, a BambuKeyAliases rename or
// an inferred equivalent.
bool on_bambu_list(const std::string &our_key);
// Bambu Studio hides this line on every Bambu Lab printer (the seven *_jerk lines at 02.09.01.70).
bool hidden_by_bambu_on_bbl(const std::string &our_key);
// Number of our keys on the Bambu list (for tests and logs).
size_t bambu_list_size();
} // namespace SettingsViewKeys

// Visibility of one option line before the per-printer / per-value toggles (`toggle_visible`, which the
// caller ANDs in). option_ids: the line's option ids ("key" or "key#index"); line_mode: the line's mode
// (the mode of its first option, as today). A line with no option (a widget-only row) is decided by the
// group: see widget_line_show(). `row`: the key the line is hidden by in the Custom view, when it is not that of
// its first option (a line of the object tabs that lost options).
LineShow line_show(const ViewFilter &filter, const std::vector<std::string> &option_ids, ConfigOptionMode line_mode,
                   const std::string &row = std::string());
// Custom view: the line does not show, and would if the user had not hidden it.
bool     line_hidden_by_user(const ViewFilter &filter, const std::vector<std::string> &option_ids, ConfigOptionMode line_mode,
                             const std::string &row = std::string());
// A widget-only line: shown from its own level (widget_mode, comSimple unless the row sets one, as
// today); in the Bambu view only while its group shows at least one option line, so a widget does not
// survive alone in an emptied group. In the Custom view it also goes with the last option line the user hides,
// and out of a hidden section or page until all of that is shown again.
LineShow widget_line_show(const ViewFilter &filter, bool group_has_visible_option_line, ConfigOptionMode widget_mode = comSimple,
                          bool group_has_line_hidden_by_user = false);
inline bool shown(LineShow s) { return s != LineShow::Hidden; }
inline bool shown_although_hidden(LineShow s)
{
    return s == LineShow::ShownHiddenChanged || s == LineShow::ShownHiddenUnsaved || s == LineShow::ShownHiddenRevealed;
}

// Whether an option group shows anything, for the pages that are not on screen (the page tree only asks
// this; ConfigOptionsGroup::is_visible). One entry per option line: its mode and its option ids. As
// today, an empty group is visible (unless the user hid it) and the per-printer toggles are not consulted here.
bool group_visible(const ViewFilter &filter, const std::vector<ConfigOptionMode> &line_modes,
                   const std::vector<std::vector<std::string>> &line_ids, const std::vector<std::string> &rows = {});

// ---------------------------------------------------------------------------------------------
// Right-click "Add settings" menus of the object list (design D11, PR 5). Basic and Advanced offer what
// they always did (the menus are not level-filtered). The Bambu view offers only keys on Bambu Studio's
// list, plus the keys the item already overrides (they stay listed whatever the view), so a value
// nobody can see is never left in force. Developer mode behaves as in the tabs: our Developer keys are
// never on the Bambu list, so in Bambu they are offered only as an existing override.
// ---------------------------------------------------------------------------------------------
// One key. `overrides`: base keys the object / part / modifier already carries (may be nullptr).
bool add_settings_key_offered(SettingsView view, bool bbl_printer, const std::string &key,
                              const std::set<std::string> *overrides);
// Order-preserving filter of `keys` by add_settings_key_offered().
std::vector<std::string> filter_add_settings_keys(SettingsView view, bool bbl_printer, const std::vector<std::string> &keys,
                                                  const std::set<std::string> *overrides);

// ---------------------------------------------------------------------------------------------
// "Changed" (design rule A, fallback B): the keys of the edited preset whose value differs from the
// system preset it inherits from. A root user preset (no "inherits": its own base) and an external
// preset with no parent have no system preset: they are compared with the option defaults instead.
// ---------------------------------------------------------------------------------------------

// The preset the edited one is compared with, or nullptr when the option defaults are used.
const Preset *settings_view_reference(const PresetCollection &presets);
// Base keys of the edited preset that the Bambu view shows as changed.
std::set<std::string> settings_view_changed_options(const PresetCollection &presets, bool deep_compare = false);
// Base keys of `config` whose value differs from the option definition default (vectors compared
// element-wise against the default's first value, whatever their length).
std::set<std::string> options_differing_from_defaults(const ConfigBase &config);
// Object / part / layer-range settings: every key the item carries is an override by definition.
void add_override_keys(const ConfigBase &item_config, std::set<std::string> &out);

} // namespace Slic3r

#endif // slic3r_SettingsView_hpp_
