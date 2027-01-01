#include "SettingsFolds.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>

namespace Slic3r {

using nlohmann::json;

namespace {

const char *kind_name(SettingsFoldKind kind)
{
    switch (kind) {
    case SettingsFoldKind::Process: return "process";
    case SettingsFoldKind::Filament: return "filament";
    case SettingsFoldKind::Printer: return "printer";
    default: return "";
    }
}

json parse_object(const std::string &text)
{
    json root = json::parse(text, nullptr, false);
    return root.is_object() ? root : json::object();
}

} // namespace

bool SettingsFolds::can_fold(SettingsFoldKind kind, const std::string &page, const std::string &group)
{
    return kind != SettingsFoldKind::None && !page.empty() && !group.empty() && group.front() != '#';
}

void SettingsFolds::parse(const std::string &text)
{
    m_folded.clear();
    m_text = text;
    const json root = parse_object(text);
    for (const auto &[kind, pages] : root.items())
        if (pages.is_object())
            for (const auto &[page, groups] : pages.items())
                if (groups.is_array())
                    for (const json &group : groups)
                        if (group.is_string())
                            m_folded[kind][page].insert(group.get<std::string>());
}

bool SettingsFolds::folded(SettingsFoldKind kind, const std::string &page, const std::string &group) const
{
    if (!can_fold(kind, page, group))
        return false;
    const auto pages = m_folded.find(kind_name(kind));
    if (pages == m_folded.end())
        return false;
    const auto groups = pages->second.find(page);
    return groups != pages->second.end() && groups->second.count(group) != 0;
}

bool SettingsFolds::set(SettingsFoldKind kind, const std::string &page, const std::string &group, bool fold)
{
    if (!can_fold(kind, page, group) || folded(kind, page, group) == fold)
        return false;
    std::set<std::string> &groups = m_folded[kind_name(kind)][page];
    if (fold)
        groups.insert(group);
    else
        groups.erase(group);
    write(kind_name(kind), page);
    return true;
}

void SettingsFolds::write(const std::string &kind, const std::string &page)
{
    json  root  = parse_object(m_text);
    json &pages = root[kind];
    if (!pages.is_object())
        pages = json::object();
    json list = json::array();
    for (const std::string &group : m_folded[kind][page])
        list.push_back(group);
    if (const auto old = pages.find(page); old != pages.end() && old->is_array())
        for (const json &entry : *old)
            if (!entry.is_string())
                list.push_back(entry);
    if (list.empty())
        pages.erase(page);
    else
        pages[page] = std::move(list);
    if (pages.empty())
        root.erase(kind);
    m_text = root.empty() ? std::string() : root.dump(-1, ' ', false, json::error_handler_t::replace);
}

int settings_fold_scroll_row(const SettingsFoldScroll &s)
{
    const int unit = std::max(1, s.unit);
    const auto up  = [unit](int pixels) { return pixels <= 0 ? 0 : (pixels + unit - 1) / unit; };

    // The title moves only when something above it changed: by whole rows, to the nearest.
    const int moved = s.title_after - s.title_before;
    int       row   = s.row + (moved >= 0 ? moved + unit / 2 : moved - unit / 2) / unit;
    if (s.show_to > 0) {
        const int needed = up(s.show_to - s.view_height);
        const int title  = std::max(0, s.title_after) / unit; // the last row that still shows the title whole
        row              = std::max(row, std::min(needed, title));
    }
    return std::clamp(row, 0, up(s.page_height - s.view_height));
}

} // namespace Slic3r
