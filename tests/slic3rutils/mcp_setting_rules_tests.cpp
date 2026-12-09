#include <catch2/catch.hpp>

// Edge, phase 5 of the MCP port: the refused list of settings_set (McpSettingRules.hpp) against the settings the
// app really has. A connection key added later under a new name would pass settings_set unless it is listed, so
// this fails when the print config grows a key that looks like one. It lives here, not in automation_tests, because
// that suite does not link all of libslic3r.

#include "slic3r/GUI/Mcp/McpSettingRules.hpp"

#include "libslic3r/PrintConfig.hpp"

#include <string>

using namespace Slic3r::GUI::Mcp;

TEST_CASE("no setting that looks like a connection or a script is left writable", "[McpSettingRules]")
{
    size_t seen = 0;
    for (const auto& item : Slic3r::print_config_def.options) {
        const std::string& key   = item.first;
        const bool         looks = key.find("host") != std::string::npos || key.find("apikey") != std::string::npos ||
                                   key.find("password") != std::string::npos || key.find("post_process") != std::string::npos ||
                                   key.find("plugin") != std::string::npos || key.find("serial_number") != std::string::npos ||
                                   key.find("token") != std::string::npos || key.find("cafile") != std::string::npos;
        if (looks) {
            ++seen;
            INFO(key);
            CHECK_FALSE(refused_write_class(key).empty());
        }
    }
    // The table was read: the keys known today are among them.
    CHECK(seen >= 10);
    for (const char* key : {"print_host", "host_type", "printhost_apikey", "post_process"})
        CHECK(Slic3r::print_config_def.has(key));
}

TEST_CASE("the keys settings_get does not read are refused for writing too", "[McpSettingRules]")
{
    for (const auto& item : Slic3r::print_config_def.options)
        if (refused_read(item.first)) {
            INFO(item.first);
            CHECK_FALSE(refused_write_class(item.first).empty());
        }
}
