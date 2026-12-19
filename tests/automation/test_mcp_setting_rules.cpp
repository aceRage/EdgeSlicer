#include <catch2/catch.hpp>

// Edge, phase 5 of the MCP port: the preset keys settings_set refuses and settings_get does not read
// (McpSettingRules.hpp).

#include "slic3r/GUI/Mcp/McpSettingRules.hpp"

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

TEST_CASE("widget_set and widget_click refuse a field bound to a refused key, as settings_set does", "[McpSettingRules]")
{
    // The key as a field's tooltip names it, with the list index a per-extruder field carries.
    CHECK(refused_write_class_of_field("print_host") == "connection");
    CHECK(refused_write_class_of_field("printhost_apikey") == "connection");
    CHECK(refused_write_class_of_field("host_type") == "connection");
    CHECK(refused_write_class_of_field("bbl_use_printhost") == "connection");
    CHECK(refused_write_class_of_field("print_host_webui") == "connection");
    CHECK(refused_write_class_of_field("post_process") == "program");
    CHECK(refused_write_class_of_field("post_process[0]") == "program");
    CHECK(refused_write_class_of_field("bed_custom_texture") == "file");
    CHECK(refused_write_class_of_field("layer_height").empty());
    CHECK(refused_write_class_of_field("nozzle_diameter[1]").empty());
    CHECK(refused_write_class_of_field("").empty());
}

TEST_CASE("every refused class says why", "[McpSettingRules]")
{
    for (const char* cls : {"connection", "program", "file"})
        CHECK(refused_class_reason(cls).size() > 10);
    CHECK_FALSE(refused_class_reason("other").empty());
}

TEST_CASE("settings_get does not read a secret", "[McpSettingRules]")
{
    for (const char* key : {"printhost_apikey", "printhost_user", "printhost_password", "hub_token", "printhost_cafile", "flashforge_serial_number"})
        CHECK(refused_read(key));
    for (const char* key : {"print_host", "printhost_port", "layer_height", "host_type"})
        CHECK_FALSE(refused_read(key));
    // An address is given, unless it carries a user name or password.
    CHECK_FALSE(refused_read_value("print_host", "192.0.2.1"));
    CHECK_FALSE(refused_read_value("print_host", "http://printer.test:7125/"));
    CHECK(refused_read_value("print_host", "http://user:secret@printer.test/"));
    CHECK(refused_read_value("print_host_webui", "user@printer.test"));
    CHECK_FALSE(refused_read_value("filament_notes", "mail me@example.test"));
}
