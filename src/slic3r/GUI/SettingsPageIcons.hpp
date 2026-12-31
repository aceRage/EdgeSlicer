#pragma once

// Edge: which icon (resources/images/<name>.svg) stands for a page of the sidebar's settings in the icon strip.

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI {

struct SettingsPageIcon
{
    const char *title; // the page's own title, untranslated
    const char *icon;
};

// The pages whose own icon (Tab::add_options_page()) does not do here: it is hard to make out at this size, or it is the
// empty one. The object list, the unsaved changes and the placeholder windows go on with the page's own.
inline const std::vector<SettingsPageIcon> &settings_page_icons()
{
    static const std::vector<SettingsPageIcon> icons{
        {"Quality", "param_layer_height"},
        {"Strength", "param_infill"},
        {"Multimaterial", "settings_page_multi_material"},
        {"Filament", "custom-gcode_filament"},
        {"Frequent", "param_settings"},
        {"Plate Settings", "settings_page_plate"},
    };
    return icons;
}

// The icon of a page; empty for none, and the strip shows the first letter of the page's name.
inline std::string settings_page_icon(const std::string &title, const std::string &own_icon)
{
    const auto &icons = settings_page_icons();
    if (const auto it = std::find_if(icons.begin(), icons.end(), [&title](const SettingsPageIcon &i) { return title == i.title; }); it != icons.end())
        return it->icon;
    return own_icon == "empty" ? std::string() : own_icon;
}

}} // namespace Slic3r::GUI
