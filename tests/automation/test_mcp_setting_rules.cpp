#include <catch2/catch.hpp>

// Edge, phase 5 of the MCP port: the preset keys settings_set refuses and settings_get does not read
// (McpSettingRules.hpp).

#include "slic3r/GUI/Mcp/McpSettingRules.hpp"

#include "libslic3r/PrintConfig.hpp"

#include <string>

using namespace Slic3r::GUI::Mcp;

TEST_CASE("settings_set refuses the keys that say where a printer is", "[McpSettingRules]")
{
    for (const char* key : {"host_type", "print_host", "print_host_webui", "bbl_use_printhost", "flashforge_serial_number", "printhost_apikey",
                            "printhost_cafile", "printhost_port", "printhost_authorization_type", "printhost_user", "printhost_password",
                            "printhost_ssl_ignore_revoke", "printhost_something_new", "hub_token"})
        CHECK(refused_write_class(key) == "connection");
}

TEST_CASE("settings_set refuses the keys that run a program or open a file", "[McpSettingRules]")
{
    for (const char* key : {"post_process", "post_process_after_slicing", "post_process_at_export", "slicing_pipeline_plugin", "plugins",
                            "print_plugin_config_overrides"})
        CHECK(refused_write_class(key) == "program");
    for (const char* key : {"bed_custom_model", "bed_custom_texture"})
        CHECK(refused_write_class(key) == "file");
}

TEST_CASE("settings_set writes ordinary settings", "[McpSettingRules]")
{
    for (const char* key : {"layer_height", "wall_loops", "sparse_infill_density", "nozzle_temperature", "machine_start_gcode", "printable_area",
                            "printer_model", "print_sequence", "enable_support", "printer_notes", "host", "printhostx"})
        CHECK(refused_write_class(key).empty());
}

TEST_CASE("every refused class says why", "[McpSettingRules]")
{
    for (const char* cls : {"connection", "program", "file"})
        CHECK(refused_class_reason(cls).size() > 10);
    CHECK_FALSE(refused_class_reason("other").empty());
}

TEST_CASE("settings_get does not read a secret", "[McpSettingRules]")
{
    for (const char* key : {"printhost_apikey", "printhost_user", "printhost_password", "hub_token"})
        CHECK(refused_read(key));
    for (const char* key : {"print_host", "printhost_port", "layer_height", "host_type"})
        CHECK_FALSE(refused_read(key));
}

// The list is checked against the settings the app really has: a connection key added later under a new name would
// pass settings_set unless it is listed, so this fails when the print config grows a key that looks like one.
TEST_CASE("no setting that looks like a connection or a script is left writable", "[McpSettingRules]")
{
    for (const auto& [key, def] : Slic3r::print_config_def.options) {
        const bool looks = key.find("host") != std::string::npos || key.find("apikey") != std::string::npos || key.find("password") != std::string::npos ||
                           key.find("post_process") != std::string::npos || key.find("plugin") != std::string::npos ||
                           key.find("serial_number") != std::string::npos || key.find("token") != std::string::npos;
        if (looks) {
            INFO(key);
            CHECK_FALSE(refused_write_class(key).empty());
        }
    }
}
