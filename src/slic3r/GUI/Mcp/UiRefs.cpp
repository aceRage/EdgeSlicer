#include "libslic3r/AsciiCtype.hpp"
#include "UiRefs.hpp"
#include "ProblemText.hpp"
#include "WebPageRules.hpp"

#include "slic3r/GUI/CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Orca marks colored text and icons with control characters, and draws its icons as glyphs at
// U+0800-U+085F (imconfig.h; UTF-8 E0 A0 80 to E0 A1 9F); drop them and the padding.
static std::string without_glyphs(const std::string& out, bool keep_lines)
{
    std::string clean;
    for (std::size_t i = 0; i < out.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(out[i]);
        if (c == 0xE0 && i + 2 < out.size()) {
            const unsigned char c1 = static_cast<unsigned char>(out[i + 1]), c2 = static_cast<unsigned char>(out[i + 2]);
            if (c1 == 0xA0 || (c1 == 0xA1 && c2 <= 0x9F)) {
                i += 2;
                continue;
            }
        }
        if (c >= 0x20 || (keep_lines && c == '\n'))
            clean.push_back(char(c));
    }
    const auto first = clean.find_first_not_of(" \n");
    if (first == std::string::npos)
        return {};
    return clean.substr(first, clean.find_last_not_of(" \n") - first + 1);
}

std::string clean_imgui_label(const std::string& label)
{
    return without_glyphs(label.substr(0, label.find("##")), false);
}

std::string clean_imgui_text(const std::string& text, bool& cut)
{
    return reply_text(mask_panel_text(without_glyphs(text, true)), kMaxProblemText, &cut);
}

std::string imgui_label_name(const std::string& label)
{
    const auto hash = label.find("##");
    if (hash == std::string::npos)
        return {};
    const auto start = label.find_first_not_of('#', hash);
    return start == std::string::npos ? std::string() : clean_imgui_label(label.substr(start));
}

std::string imgui_window_label(const std::string& window)
{
    return clean_imgui_label(window.substr(0, window.find('/')));
}

UiRect intersection(const UiRect& a, const UiRect& b)
{
    const int left = std::max(a.x, b.x), top = std::max(a.y, b.y);
    const int right = std::min(a.x + a.w, b.x + b.w), bottom = std::min(a.y + a.h, b.y + b.h);
    return {left, top, std::max(0, right - left), std::max(0, bottom - top)};
}

Shown shown_within(const UiRect& control, const std::vector<ClipStep>& above)
{
    if (control.w <= 0 || control.h <= 0)
        return Shown::OffScreen;
    UiRect seen = control;
    for (const ClipStep& step : above) {
        const UiRect& c     = step.client;
        const bool    out_x = seen.x + seen.w <= c.x || seen.x >= c.x + c.w;
        const bool    out_y = seen.y + seen.h <= c.y || seen.y >= c.y + c.h;
        if (out_x || out_y) {
            // A window without a client area (collapsed) shows nothing, however it scrolls.
            const bool reachable = c.w > 0 && c.h > 0 && (!out_x || step.scrolls_x) && (!out_y || step.scrolls_y);
            return reachable ? Shown::ScrolledOut : Shown::OffScreen;
        }
        seen = intersection(seen, c);
    }
    return Shown::Visible;
}

std::string shown_mark(Shown shown)
{
    return shown == Shown::ScrolledOut ? "scrolled out" : shown == Shown::OffScreen ? "off-screen" : "";
}

int scroll_delta(int pos, int size, int client_size)
{
    if (pos < 0)
        return pos;
    if (pos + size > client_size)
        return std::min(pos, pos + size - client_size);
    return 0;
}

int scroll_units(int delta, int pixels_per_unit)
{
    if (pixels_per_unit <= 0 || delta == 0)
        return 0;
    const int units = (std::abs(delta) + pixels_per_unit - 1) / pixels_per_unit;
    return delta < 0 ? -units : units;
}

std::string format_snapshot(const std::vector<UiNode>& nodes, std::size_t omitted)
{
    std::string out;
    for (const UiNode& n : nodes) {
        out.append(std::size_t(n.depth) * 2, ' ');
        out += "[" + n.ref + "] " + n.kind;
        // One node per line: line breaks in multiline text show as \n.
        auto one_line = [](std::string s) {
            for (std::size_t at = s.find('\n'); at != std::string::npos; at = s.find('\n', at + 2))
                s.replace(at, 1, "\\n");
            return s;
        };
        if (!n.label.empty())
            out += " \"" + one_line(n.label) + "\"";
        if (!n.value.empty())
            out += " = \"" + one_line(n.value) + "\"";
        if (!n.cls.empty() && n.cls != n.kind)
            out += " (" + n.cls + ")";
        if (!n.name.empty())
            out += " name=" + n.name;
        if (!n.option.empty())
            out += " option=" + n.option;
        if (!n.window.empty())
            out += " in \"" + n.window + "\"";
        if (n.checked >= 0)
            out += n.checked == 2 ? " [mixed]" : n.checked ? " [checked]" : " [unchecked]";
        if (n.selection >= 0)
            out += " selected=" + std::to_string(n.selection);
        if (!n.enabled)
            out += " [disabled]";
        if (n.focused)
            out += " [focused]";
        if (!n.note.empty())
            out += " [" + n.note + "]";
        if (!n.shown.empty())
            out += " [" + n.shown + "]";
        if (n.w > 0 && n.h > 0)
            out += " @" + std::to_string(n.x) + "," + std::to_string(n.y) + " " + std::to_string(n.w) + "x" + std::to_string(n.h);
        out += "\n";
    }
    if (omitted > 0)
        out += "... " + std::to_string(omitted) + " more nodes; narrow with target, query or a larger max_nodes (max_web_nodes for web pages)\n";
    return out;
}

namespace {

// What a menu label is matched and numbered by: lower case, trimmed, without the in-use marker and
// trailing dots ("...", or the ellipsis character some translations use).
std::string menu_key(std::string label, std::string current)
{
    for (std::string* s : {&label, &current})
        for (char& c : *s)
            c = Slic3r::ascii_tolower(c);
    const auto trim = [&label] {
        const auto first = label.find_first_not_of(' ');
        label = first == std::string::npos ? std::string() : label.substr(first, label.find_last_not_of(' ') - first + 1);
    };
    trim();
    if (!current.empty() && label.size() >= current.size() && label.compare(label.size() - current.size(), current.size(), current) == 0)
        label.resize(label.size() - current.size());
    for (;;) {
        if (!label.empty() && label.back() == '.')
            label.pop_back();
        else if (label.size() >= 3 && label.compare(label.size() - 3, 3, "\xE2\x80\xA6") == 0)
            label.resize(label.size() - 3);
        else
            break;
    }
    trim();
    return label;
}

// The `n`-th child of `parent` (counting from 1) whose label has `key`.
int menu_child(const std::vector<MenuEntry>& entries, int parent, const std::string& key, int n, const std::string& current)
{
    for (std::size_t i = 0; i < entries.size(); ++i)
        if (entries[i].parent == parent && menu_key(entries[i].label, current) == key && --n == 0)
            return int(i);
    return -1;
}

} // namespace

void name_menu_entries(std::vector<MenuEntry>& entries, const std::string& current)
{
    std::map<std::pair<int, std::string>, int> seen;
    for (MenuEntry& e : entries) {
        const int         n     = ++seen[{e.parent, menu_key(e.label, current)}];
        const std::string label = n > 1 ? e.label + " #" + std::to_string(n) : e.label;
        e.path                  = e.parent < 0 ? label : entries[std::size_t(e.parent)].path + ">" + label;
    }
}

nlohmann::json menu_listing(const std::vector<MenuEntry>& entries, int under)
{
    nlohmann::json items = nlohmann::json::array(), disabled = nlohmann::json::array(), checked = nlohmann::json::array();
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const MenuEntry& e = entries[i];
        int              p = e.parent;
        while (under >= 0 && p >= 0 && p != under)
            p = entries[std::size_t(p)].parent;
        if (e.submenu || (under >= 0 && p != under))
            continue;
        items.push_back(e.path);
        if (!e.enabled)
            disabled.push_back(e.path);
        if (e.checked)
            checked.push_back(e.path);
    }
    nlohmann::json out{{"items", std::move(items)}};
    if (!disabled.empty())
        out["disabled"] = std::move(disabled);
    if (!checked.empty())
        out["checked"] = std::move(checked);
    return out;
}

const MenuEntry* find_menu_entry(const std::vector<MenuEntry>& entries, const std::string& path, const std::string& current,
                                 std::string& err, nlohmann::json& details)
{
    int at = -1;
    for (std::size_t start = 0;;) {
        const std::size_t end  = path.find('>', start);
        const std::string part = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        // The label itself first: a label may end in " #2" of its own.
        int found = menu_child(entries, at, menu_key(part, current), 1, current);
        if (const auto hash = part.rfind(" #"); found < 0 && hash != std::string::npos) {
            const std::string digits = part.substr(hash + 2);
            if (!digits.empty() && digits.size() <= 4 && digits.find_first_not_of("0123456789") == std::string::npos)
                found = menu_child(entries, at, menu_key(part.substr(0, hash), current), std::atoi(digits.c_str()), current);
        }
        if (found < 0) {
            err     = "The menu has no item \"" + path + "\"";
            details = menu_listing(entries);
            return nullptr;
        }
        at = found;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    const MenuEntry& e = entries[std::size_t(at)];
    if (e.submenu) {
        err     = "\"" + e.path + "\" is a submenu; name one of its items";
        details = menu_listing(entries, at);
        return nullptr;
    }
    if (!e.enabled) {
        err     = "\"" + e.path + "\" is disabled here";
        details = menu_listing(entries);
        return nullptr;
    }
    return &e;
}

std::vector<std::string> row_segments(const nlohmann::json& row)
{
    std::vector<std::string> out;
    if (row.is_array()) {
        for (const nlohmann::json& label : row)
            if (label.is_string())
                out.push_back(label.get<std::string>());
            else
                out.clear();
        if (out.size() == row.size() && !out.empty())
            return out;
    } else if (row.is_string() && !row.get<std::string>().empty()) {
        const std::string path = row.get<std::string>();
        for (std::size_t start = 0;;) {
            const std::size_t end = path.find('>', start);
            out.push_back(path.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos)
                return out;
            start = end + 1;
        }
    }
    throw ToolFailure("row is a label path, \"Cube>Cylinder\", or an array of labels");
}

nlohmann::json row_locator(const std::vector<std::string>& path)
{
    std::string joined;
    for (const std::string& label : path) {
        if (label.find('>') != std::string::npos)
            return path;
        joined += (joined.empty() ? "" : ">") + label;
    }
    return joined;
}

bool row_matches(const std::vector<std::string>& path, const std::vector<std::string>& wanted, const std::string& current)
{
    if (wanted.empty() || wanted.size() > path.size())
        return false;
    const std::size_t skip = path.size() - wanted.size();
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        const std::string& label = path[skip + i];
        const bool marked = !current.empty() && label.size() > current.size() &&
                            label.compare(label.size() - current.size(), current.size(), current) == 0;
        if (label != wanted[i] && !(marked && label.substr(0, label.size() - current.size()) == wanted[i]))
            return false;
    }
    return true;
}

// ---- a value for a control (widget_set) ---------------------------------------------------------

namespace {

std::string trimmed_lower(const std::string& text)
{
    std::size_t a = 0, b = text.size();
    while (a < b && (text[a] == ' ' || text[a] == '\t'))
        ++a;
    while (b > a && (text[b - 1] == ' ' || text[b - 1] == '\t'))
        --b;
    std::string out = text.substr(a, b - a);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return out;
}

} // namespace

std::optional<bool> wanted_checked(const nlohmann::json& value)
{
    if (value.is_boolean())
        return value.get<bool>();
    if (value.is_number_integer() || value.is_number_unsigned()) {
        const auto n = value.get<long long>();
        if (n == 0 || n == 1)
            return n == 1;
        return std::nullopt;
    }
    if (!value.is_string())
        return std::nullopt;
    const std::string text = trimmed_lower(value.get<std::string>());
    for (const char* yes : {"true", "on", "yes", "1", "checked"})
        if (text == yes)
            return true;
    for (const char* no : {"false", "off", "no", "0", "unchecked"})
        if (text == no)
            return false;
    return std::nullopt;
}

std::optional<std::string> wanted_text(const nlohmann::json& value)
{
    if (value.is_string())
        return value.get<std::string>();
    if (value.is_boolean())
        return std::string(value.get<bool>() ? "1" : "0");
    if (value.is_number())
        return value.dump();
    return std::nullopt;
}

nlohmann::json options_listing(const std::vector<std::string>& options, std::size_t cap)
{
    nlohmann::json rows = nlohmann::json::array();
    for (std::size_t i = 0; i < options.size() && i < cap; ++i)
        rows.push_back({{"index", i}, {"label", options[i]}});
    nlohmann::json out{{"options", std::move(rows)}};
    if (options.size() > cap)
        out["omitted"] = options.size() - cap;
    return out;
}

OptionPick pick_option(const std::vector<std::string>& options, const nlohmann::json& value, const std::vector<bool>& blocked)
{
    static constexpr std::size_t kListed = 200;
    OptionPick pick;
    const auto is_blocked = [&blocked](std::size_t i) { return i < blocked.size() && blocked[i]; };
    const auto fail       = [&](std::string why) {
        pick.index   = -1;
        pick.error   = std::move(why);
        pick.details = options_listing(options, kListed);
        return pick;
    };
    if (value.is_number_integer() || value.is_number_unsigned()) {
        const long long n = value.is_number_unsigned() && value.get<unsigned long long>() > 1000000ull ? -1 : value.get<long long>();
        if (n < 0 || n >= static_cast<long long>(options.size()))
            return fail("There is no row " + value.dump() + ": the list has " + std::to_string(options.size()) + " rows, counted from 0");
        if (is_blocked(std::size_t(n)))
            return fail("Row " + std::to_string(n) + " (\"" + options[std::size_t(n)] + "\") is a heading or a row that opens something else, not a choice");
        pick.index = int(n);
        return pick;
    }
    if (!value.is_string())
        return fail("Give the row's label as a string, or its index as a whole number");
    const std::string        text = value.get<std::string>();
    std::vector<std::size_t> hits;
    for (std::size_t i = 0; i < options.size(); ++i)
        if (!is_blocked(i) && options[i] == text)
            hits.push_back(i);
    if (hits.empty()) {
        const std::string loose = trimmed_lower(text);
        for (std::size_t i = 0; i < options.size(); ++i)
            if (!is_blocked(i) && trimmed_lower(options[i]) == loose)
                hits.push_back(i);
    }
    if (hits.empty())
        return fail("\"" + text + "\" is not one of the choices");
    if (hits.size() > 1) {
        std::string where;
        for (std::size_t i : hits)
            where += (where.empty() ? "" : ", ") + std::to_string(i);
        return fail(std::to_string(hits.size()) + " rows are called \"" + text + "\": give the index of the one meant (" + where + ")");
    }
    pick.index = int(hits.front());
    return pick;
}

std::string options_note(const std::vector<std::string>& options, std::size_t cap)
{
    if (options.empty())
        return "options: none";
    std::string out = "options: ";
    for (std::size_t i = 0; i < options.size() && i < cap; ++i)
        out += (i == 0 ? "" : " | ") + (options[i].empty() ? std::string("-") : options[i]);
    if (options.size() > cap)
        out += " (+" + std::to_string(options.size() - cap) + " more)";
    return out;
}

namespace {

constexpr const char* kPlateIcons[kPlateIconCount] ={"plate", "delete", "orient", "arrange", "lock",
                                                      "settings", "name", "move_to_front", "filament_map", "imex_mode"};

} // namespace

int plate_icon_action(const std::string& name)
{
    for (int a = 0; a < kPlateIconCount; ++a)
        if (name == kPlateIcons[a])
            return a;
    return -1;
}

std::string plate_icon_name(int action) { return action >= 0 && action < kPlateIconCount ? kPlateIcons[action] : ""; }

std::pair<int, int> plate_icon_of(int picking_id) { return {picking_id / kPlateIconCount, picking_id % kPlateIconCount}; }

}}} // namespace Slic3r::GUI::Mcp
