#include "McpSettingRules.hpp"

namespace Slic3r { namespace GUI { namespace Mcp {

std::string refused_write_class(const std::string& key)
{
    static const char* const connection[] = {"host_type", "print_host", "print_host_webui", "bbl_use_printhost", "flashforge_serial_number", "hub_token"};
    for (const char* k : connection)
        if (key == k)
            return "connection";
    if (key.compare(0, 10, "printhost_") == 0 || key.compare(0, 11, "print_host_") == 0)
        return "connection";
    // post_process and its switches (post_process_after_slicing, post_process_at_export); plugins,
    // slicing_pipeline_plugin, print_plugin_config_overrides and whatever plugin key comes later.
    if (key.compare(0, 12, "post_process") == 0 || key.find("plugin") != std::string::npos)
        return "program";
    static const char* const file[] = {"bed_custom_model", "bed_custom_texture"};
    for (const char* k : file)
        if (key == k)
            return "file";
    return {};
}

std::string refused_write_class_of_field(const std::string& field_key)
{
    if (field_key.empty())
        return {};
    return refused_write_class(field_key.substr(0, field_key.find('[')));
}

bool refused_read(const std::string& key)
{
    static const char* const secret[] = {"printhost_apikey", "printhost_user", "printhost_password", "hub_token",
                                         // A file on this computer, and what names one printer.
                                         "printhost_cafile", "flashforge_serial_number"};
    for (const char* k : secret)
        if (key == k)
            return true;
    return false;
}

bool refused_read_value(const std::string& key, const std::string& value)
{
    // "user:password@host" is a way to write an address; the part before the "@" is a secret.
    return (key == "print_host" || key == "print_host_webui") && value.find('@') != std::string::npos;
}

std::string refused_class_reason(const std::string& cls)
{
    if (cls == "connection")
        return "it says where the app reaches a printer; a test copy gets its printer from a preset, not from a command";
    if (cls == "program")
        return "it names a program or plugin to run";
    if (cls == "file")
        return "it names a file the app would open by itself";
    return "it is not a setting a command may change";
}

}}} // namespace Slic3r::GUI::Mcp
