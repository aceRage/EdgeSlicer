#include "PluginPickerLogic.hpp"

#include "PluginDescriptor.hpp"
#include "PluginManager.hpp"

#include <algorithm>

namespace Slic3r { namespace plugin_picker {

namespace {

const CapabilityRow* find_row(const std::vector<CapabilityRow>& rows, PluginCapabilityType type, const std::string& name, bool enabled_only)
{
    for (const CapabilityRow& row : rows)
        if (row.type == type && row.name == name && (!enabled_only || row.enabled))
            return &row;
    return nullptr;
}

} // namespace

std::vector<Choice> choices_for(const std::vector<CapabilityRow>& rows, PluginCapabilityType type, const std::vector<std::string>& selected)
{
    std::vector<Choice> out;
    if (type == PluginCapabilityType::Unknown)
        return out;
    for (const CapabilityRow& row : rows) {
        if (row.type != type || !row.enabled || row.name.empty() || row.plugin_key.empty())
            continue;
        if (std::find(selected.begin(), selected.end(), row.name) != selected.end())
            continue;
        const std::string package = row.package_name.empty() ? row.plugin_key : row.package_name;
        Choice choice;
        choice.plugin_key  = row.plugin_key;
        choice.name        = row.name;
        choice.label       = row.name + " \xE2\x80\x94 " + package; // em dash
        choice.description = package;
        out.push_back(std::move(choice));
    }
    std::sort(out.begin(), out.end(), [](const Choice& a, const Choice& b) {
        return a.name == b.name ? a.plugin_key < b.plugin_key : a.name < b.name;
    });
    // Capability names are what the preset stores, so two plugins offering the same name would be
    // indistinguishable once picked: keep the first (by plugin key), as the resolver does.
    out.erase(std::unique(out.begin(), out.end(), [](const Choice& a, const Choice& b) { return a.name == b.name; }), out.end());
    return out;
}

std::string display_value(const std::vector<CapabilityRow>& rows, PluginCapabilityType type, const std::string& value)
{
    if (value.empty())
        return {};
    if (const CapabilityRow* row = find_row(rows, type, value, /*enabled_only=*/true)) {
        const std::string package = row->package_name.empty() ? row->plugin_key : row->package_name;
        return value + " \xE2\x80\x94 " + package;
    }
    if (find_row(rows, type, value, /*enabled_only=*/false) != nullptr)
        return value + " (disabled)";
    return value + " (not installed)";
}

void normalize_values(std::vector<std::string>& values)
{
    std::vector<std::string> out;
    for (const std::string& v : values)
        if (!v.empty() && std::find(out.begin(), out.end(), v) == out.end())
            out.push_back(v);
    values.swap(out);
}

bool add_value(std::vector<std::string>& values, const std::string& value)
{
    if (value.empty() || std::find(values.begin(), values.end(), value) != values.end())
        return false;
    values.push_back(value);
    return true;
}

bool replace_value(std::vector<std::string>& values, size_t index, const std::string& value)
{
    if (index >= values.size() || value.empty() || values[index] == value)
        return false;
    if (std::find(values.begin(), values.end(), value) != values.end())
        return false; // already listed in another row
    values[index] = value;
    return true;
}

bool remove_value(std::vector<std::string>& values, size_t index)
{
    if (index >= values.size())
        return false;
    values.erase(values.begin() + static_cast<std::ptrdiff_t>(index));
    return true;
}

std::vector<CapabilityRow> rows_from_plugin_manager()
{
    std::vector<CapabilityRow> rows;
    PluginManager&             manager = PluginManager::instance();
    for (const auto& capability : manager.get_plugin_capabilities(/*plugin_key=*/"", PluginCapabilityType::Unknown, /*only_enabled=*/false)) {
        if (!capability)
            continue;
        CapabilityRow row;
        row.plugin_key = capability->audit_plugin_key();
        row.name       = capability->name();
        row.type       = capability->type();
        row.enabled    = capability->is_enabled();
        PluginDescriptor descriptor;
        if (manager.try_get_plugin_descriptor(row.plugin_key, descriptor))
            row.package_name = descriptor.name;
        rows.push_back(std::move(row));
    }
    return rows;
}

}} // namespace Slic3r::plugin_picker
