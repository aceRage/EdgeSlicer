#ifndef slic3r_GUI_TabVisibility_hpp_
#define slic3r_GUI_TabVisibility_hpp_

// Hidden main-window tabs (the gear at the end of the tab row, owner 2026-12-03). Kept free of
// wxWidgets so it can be unit tested (tests/slic3rutils/tab_visibility_tests.cpp).
//
// A hidden tab keeps its page in the notebook (the TabPosition indices never move); only its button
// goes. Tabs are named by stable keys, never by index: the built-in ones by name, plugin page tabs
// by "plugin:<plugin key>/<page name>". The set is saved in the app config under config_key as the
// keys joined with ';' (each key escaped, so any plugin or page name round-trips). Keys of tabs that
// do not exist right now (a plugin not loaded yet, Calibration on a printer without it) are kept, so
// they stay hidden when the tab comes back.
//
// Prepare, Preview and Device can never be hidden. Selecting a hidden tab (Send -> Device, a plugin
// opening its page, Calibration from a menu, a hub link ...) shows it again, so the action still
// works; the notebook's own fallback after a page is removed skips hidden tabs instead.

#include "MainTabs.hpp"

#include <cstddef>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {
namespace GUI {
namespace TabVisibility {

inline const char *config_key() { return "hidden_tabs"; }

// Keys of the built-in tabs that are not at a fixed position.
inline const char *layerling_key() { return "layerling"; }
inline const char *calibration_key() { return "calibration"; }
inline const char *worklist_key() { return "worklist"; }

// The key of the built-in tab at a fixed TabPosition, "" for none (Calibration moves with the
// printer kind and Layerling is optional: those are found by window, see the keys above).
inline std::string key_for_position(int tab)
{
    switch (tab) {
    case MainTabs::Home: return "home";
    case MainTabs::Editor3D: return "prepare";
    case MainTabs::Preview: return "preview";
    case MainTabs::Showcase: return "showcase";
    case MainTabs::Monitor: return "device";
    case MainTabs::Stream: return "stream";
    case MainTabs::Printers: return "printers";
    case MainTabs::Project: return "project";
    default: return std::string();
    }
}

inline std::string plugin_page_key(const std::string &plugin_key, const std::string &page_name)
{
    return "plugin:" + plugin_key + "/" + page_name;
}

// Prepare, Preview and Device are always shown.
inline bool is_locked(const std::string &key) { return key == "prepare" || key == "preview" || key == "device"; }
inline bool can_hide(const std::string &key) { return !key.empty() && !is_locked(key); }

namespace detail {
inline std::string escape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '%')
            out += "%25";
        else if (c == ';')
            out += "%3B";
        else if (c == '\n')
            out += "%0A";
        else if (c == '\r')
            out += "%0D";
        else
            out += c;
    }
    return out;
}

inline int hex_value(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

inline std::string unescape(const std::string &s)
{
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex_value(s[i + 1]), lo = hex_value(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += char(hi * 16 + lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

inline std::string trim(const std::string &s)
{
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t'))
        --e;
    return s.substr(b, e - b);
}
} // namespace detail

// The saved value -> the hidden set. Empty pieces and locked keys are dropped.
inline std::set<std::string> parse(const std::string &value)
{
    std::set<std::string> out;
    std::size_t start = 0;
    while (start <= value.size()) {
        std::size_t end = value.find(';', start);
        if (end == std::string::npos)
            end = value.size();
        const std::string key = detail::unescape(detail::trim(value.substr(start, end - start)));
        if (can_hide(key))
            out.insert(key);
        start = end + 1;
    }
    return out;
}

// The hidden set -> the saved value (sorted, locked keys dropped).
inline std::string serialize(const std::set<std::string> &hidden)
{
    std::string out;
    for (const std::string &key : hidden) {
        if (!can_hide(key))
            continue;
        if (!out.empty())
            out += ';';
        out += detail::escape(key);
    }
    return out;
}

// Hide or show one tab. Returns true when the set changed. Locked and empty keys never go in.
inline bool set_hidden(std::set<std::string> &hidden, const std::string &key, bool hide)
{
    if (hide)
        return can_hide(key) && hidden.insert(key).second;
    return hidden.erase(key) > 0;
}

// A tab is being selected. Returns true when it must be shown again first: it is hidden and the
// selection is a real one (code or the user), not the notebook's own fallback after a page was
// removed (that one is redirected to a shown tab instead, see fallback_selection).
inline bool unhide_on_select(const std::set<std::string> &hidden, const std::string &key, bool removal_fallback)
{
    return !removal_fallback && !key.empty() && hidden.count(key) > 0;
}

// The notebook picked `wanted` by itself after a page was removed. `shown[i]` says whether page i's
// button is shown. Returns `wanted` when it is shown, else the nearest shown page before it, else
// the nearest after it, else `wanted` (nothing shown at all).
inline int fallback_selection(int wanted, const std::vector<bool> &shown)
{
    const int n = int(shown.size());
    if (wanted < 0 || wanted >= n || shown[wanted])
        return wanted;
    for (int i = wanted - 1; i >= 0; --i)
        if (shown[i])
            return i;
    for (int i = wanted + 1; i < n; ++i)
        if (shown[i])
            return i;
    return wanted;
}

// Ctrl+Tab style stepping: the next shown page after `current` (wrapping), or -1 when none.
inline int next_shown(int current, bool forward, const std::vector<bool> &shown)
{
    const int n = int(shown.size());
    if (n == 0)
        return -1;
    for (int step = 1; step <= n; ++step) {
        const int i = ((current + (forward ? step : -step)) % n + n) % n;
        if (i != current && shown[i])
            return i;
    }
    return -1;
}

} // namespace TabVisibility
} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_TabVisibility_hpp_
