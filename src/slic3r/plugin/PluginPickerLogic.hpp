#pragma once

// Logic behind the plugin picker field (GUIType::plugin_picker, e.g. slicing_pipeline_plugin in the
// process settings). Kept free of wx so the slic3rutils tests can check it; the field and the
// dialog in GUI/ only draw what these functions return. Flag ON only (EDGE_PYTHON_PLUGINS).

#include "PythonPluginInterface.hpp"

#include <string>
#include <vector>

namespace Slic3r { namespace plugin_picker {

// One installed capability, as the picker sees it.
struct CapabilityRow
{
    std::string          plugin_key;
    std::string          package_name; // the plugin's display name; empty falls back to plugin_key
    std::string          name;         // the capability name stored in the preset
    PluginCapabilityType type    = PluginCapabilityType::Unknown;
    bool                 enabled = false;
};

// One entry the dialog offers.
struct Choice
{
    std::string plugin_key;
    std::string name;
    std::string label;       // "<capability> - <plugin>"
    std::string description; // the plugin's display name
};

// Enabled capabilities of `type`, sorted by name then plugin key. Capabilities already in
// `selected` are left out, so the same plugin is never added twice. Empty when nothing fits:
// the field then says so instead of opening an empty dialog.
std::vector<Choice> choices_for(const std::vector<CapabilityRow>& rows, PluginCapabilityType type, const std::vector<std::string>& selected);

// Text for a stored value: the capability name, marked when it no longer resolves to an enabled
// capability of `type` (plugin removed, disabled or not loaded), so a stale preset entry shows.
std::string display_value(const std::vector<CapabilityRow>& rows, PluginCapabilityType type, const std::string& value);

// List edits on the stored values. Empty strings are dropped; a duplicate is never added.
// Each returns true when `values` changed.
bool add_value(std::vector<std::string>& values, const std::string& value);
bool replace_value(std::vector<std::string>& values, size_t index, const std::string& value);
bool remove_value(std::vector<std::string>& values, size_t index);
void normalize_values(std::vector<std::string>& values);

// The installed capabilities from PluginManager (any state), for choices_for/display_value.
std::vector<CapabilityRow> rows_from_plugin_manager();

}} // namespace Slic3r::plugin_picker
