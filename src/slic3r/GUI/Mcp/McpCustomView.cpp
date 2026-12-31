#include "McpCustomView.hpp"

#include "McpReach.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

const char* settings_view_name(ViewChoice choice)
{
    switch (choice) {
    case ViewChoice::Basic: return "basic";
    case ViewChoice::Bambu: return "bambu";
    case ViewChoice::Custom: return "custom";
    default: return "advanced";
    }
}

std::optional<ViewChoice> settings_view_by_name(const std::string& name)
{
    for (int i = 0; i < view_choice_count; ++i)
        if (name == settings_view_name(ViewChoice(i)))
            return ViewChoice(i);
    return std::nullopt;
}

namespace {

std::string text_of(const json& entry, const char* name)
{
    const auto it = entry.find(name);
    return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
}

template<class Parts> int index_by_key(const Parts& parts, const std::string& wanted)
{
    std::vector<PageName> names;
    for (const auto& part : parts)
        names.push_back({part.key, part.key});
    return match_settings_page(names, wanted);
}

CustomViewRefusal edit_custom_view_entry(CustomViewEditor& editor, const json& entry, bool show)
{
    if (!entry.is_object())
        return {"invalid_argument", "An entry of hide or show is {type, page, section} or {type, setting}", {}};
    const std::string    type = text_of(entry, "type");
    const CustomViewKind kind = type.empty() || type == "process" ? CustomViewKind::Process :
                                type == "filament"                ? CustomViewKind::Filament :
                                type == "printer"                 ? CustomViewKind::Printer :
                                                                    CustomViewKind::None;
    if (kind == CustomViewKind::None)
        return {"invalid_argument", "type is process, filament or printer", {}};
    const std::string setting = text_of(entry, "setting"), page = text_of(entry, "page"), section = text_of(entry, "section");
    if (setting.empty() == page.empty())
        return {"invalid_argument", "Give page (with section, or alone) or setting", {}};
    const auto& pages    = editor.catalogue().pages(kind);
    const auto  last_one = [](const std::string& name) {
        return CustomViewRefusal{"last_page", "No page of these settings would be left without " + name, name};
    };
    if (setting.empty()) {
        const int p = index_by_key(pages, page);
        if (p < 0)
            return {"no_such_page", "No page \"" + page + "\" in these settings", page};
        const int s = section.empty() ? -1 : index_by_key(pages[size_t(p)].sections, section);
        if (!section.empty() && s < 0)
            return {"no_such_section", "The page has no section \"" + section + "\"", section};
        return editor.set_shown(kind, p, s, -1, show) ? CustomViewRefusal() : last_one(section.empty() ? page : section);
    }
    bool found = false;
    for (size_t p = 0; p < pages.size(); ++p)
        for (size_t s = 0; s < pages[p].sections.size(); ++s) {
            const auto& rows = pages[p].sections[s].rows;
            for (size_t r = 0; r < rows.size(); ++r)
                // A row by any setting of it; it hides as a whole.
                if (std::any_of(rows[r].ids.begin(), rows[r].ids.end(), [&](const std::string& id) { return SettingsViewKeys::base_key(id) == setting; })) {
                    found = true;
                    if (!editor.set_shown(kind, int(p), int(s), int(r), show))
                        return last_one(setting);
                }
        }
    return found ? CustomViewRefusal() : CustomViewRefusal{"no_such_setting", "No row of these settings has \"" + setting + "\"", setting};
}

} // namespace

CustomViewRefusal edit_custom_view(CustomViewEditor& editor, const json& wanted)
{
    if (!wanted.is_object() || wanted.empty())
        return {"invalid_argument", "custom_view takes base, reset, hide and show", {}};
    if (const auto reset = wanted.find("reset"); reset != wanted.end() && reset->is_boolean() && reset->get<bool>())
        editor.reset_all();
    if (const std::string base = text_of(wanted, "base"); !base.empty()) {
        const std::optional<ViewChoice> choice = settings_view_by_name(base);
        if (!choice || *choice == ViewChoice::Custom)
            return {"invalid_argument", "base is basic, advanced or bambu", {}};
        editor.set_base(*choice);
    }
    for (const bool show : {true, false}) // what comes into view first: the last page may be exchanged in one call
        if (const auto list = wanted.find(show ? "show" : "hide"); list != wanted.end() && list->is_array())
            for (const json& entry : *list)
                if (CustomViewRefusal refusal = edit_custom_view_entry(editor, entry, show); !refusal.code.empty())
                    return refusal;
    return {};
}

}}} // namespace Slic3r::GUI::Mcp
