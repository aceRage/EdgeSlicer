#pragma once

// view_set's settings views: their names, and what its `custom_view` hides and shows in the Custom one. Not in
// McpReach.cpp: this uses libslic3r's CustomViewEditor, which the automation core's own tests do not link.

#include "libslic3r/CustomViewEdit.hpp"

#include <nlohmann/json.hpp>

#include <optional>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

// "basic", "advanced", "bambu", "custom".
const char*               settings_view_name(ViewChoice choice);
std::optional<ViewChoice> settings_view_by_name(const std::string& name);

struct CustomViewRefusal
{
    std::string code; // empty: done
    std::string message;
    std::string page; // the page or setting named
};
// view_set's `custom_view` on a layout: {base, reset, hide: [...], show: [...]}, an entry
// {type: process | filament | printer, page, section, setting}. Stops at the first entry it refuses: the caller then
// leaves the layout as it was.
CustomViewRefusal edit_custom_view(CustomViewEditor& editor, const nlohmann::json& wanted);

}}} // namespace Slic3r::GUI::Mcp
