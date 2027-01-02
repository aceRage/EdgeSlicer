// The settings that say which printer, or whose printer, a file came from (printer_identity_keys(), PrintConfig.hpp) stay
// out of every file made to be passed on. The Flashforge serial number was missing from one hand-written list after the
// other (G-code settings block, project 3MF, exported preset bundle), so there is one list now, and the first case here
// fails for a new connection setting that is neither in it nor named as a plain switch below.
#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "../fff_print/test_data.hpp"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

// Connection settings that name nobody: a kind of host or a switch. The G-code keeps them.
const std::set<std::string> &plain_connection_switches()
{
    static const std::set<std::string> keys{"bbl_use_printhost", "host_type", "printhost_authorization_type",
                                            "printhost_ssl_ignore_revoke"};
    return keys;
}

bool looks_like_connection_key(const std::string &key)
{
    for (const char *part : {"host", "serial", "token", "password", "apikey", "api_key", "access_code", "secret", "cafile", "webui",
                             "_user", "email", "account", "device_id", "dev_id", "auth"})
        if (key.find(part) != std::string::npos)
            return true;
    return false;
}

} // namespace

TEST_CASE("Every connection setting is kept out of exported files or is a plain switch", "[Config][PrinterIdentity]")
{
    std::set<std::string> found;
    for (const auto &[key, def] : print_config_def.options)
        if (looks_like_connection_key(key))
            found.insert(key);
    // What a printer connection is made of, whatever its name looks like.
    for (const std::string &key : PhysicalPrinter::printer_options())
        if (key != "preset_name" && key != "preset_names" && key != "printer_technology")
            found.insert(key);

    REQUIRE(found.size() >= 12);
    for (const std::string &key : found) {
        INFO(key << ": add it to printer_identity_keys(), or to plain_connection_switches() here when it names no printer and no person");
        CHECK(is_printer_identity_key(key) != (plain_connection_switches().count(key) != 0));
    }
}

TEST_CASE("The printer identity keys are real settings and banned from the G-code settings block", "[Config][PrinterIdentity]")
{
    REQUIRE(printer_identity_keys().size() >= 8);
    CHECK(is_printer_identity_key("flashforge_serial_number"));
    CHECK(PresetBundle::printer_host_address_keys() == printer_identity_keys());
    for (const std::string &key : printer_identity_keys()) {
        INFO(key);
        CHECK(print_config_def.get(key) != nullptr);
        CHECK(is_gcode_full_config_banned(key));
    }
    for (const std::string &key : plain_connection_switches()) {
        INFO(key);
        CHECK(print_config_def.get(key) != nullptr);
        CHECK_FALSE(is_gcode_full_config_banned(key));
    }
    // The hub's token is a command line option, never part of a print's settings.
    CHECK(print_config_def.get("hub_token") == nullptr);
}

// A project copy for a plugin (Format/SharedProjectCopy.hpp) also leaves out what belongs to this computer.
TEST_CASE("Every setting that looks like a path, a command or a plugin stays out of shared project copies", "[Config][PrinterIdentity]")
{
    // The names look like one of them, the values are not: how a tool moves, a picture's size and so on.
    const std::set<std::string> plain{};
    size_t found = 0;
    for (const auto &[key, def] : print_config_def.options) {
        bool looks = false;
        for (const char *part : {"_path", "path_", "script", "post_process", "plugin", "url", "bed_custom", "folder", "directory"})
            looks = looks || key.find(part) != std::string::npos;
        if (!looks || (def.type != coString && def.type != coStrings))
            continue;
        ++found;
        INFO(key << ": add it to shared_copy_excluded_keys(), or to plain here when it names nothing of this computer");
        CHECK(is_shared_copy_excluded_key(key) != (plain.count(key) != 0));
    }
    CHECK(found >= 6);
    for (const std::string &key : shared_copy_excluded_keys()) {
        INFO(key);
        CHECK(print_config_def.get(key) != nullptr);
    }
    for (const std::string &key : printer_identity_keys()) {
        INFO(key);
        CHECK(is_secret_config_key(key));
        CHECK(is_shared_copy_excluded_key(key));
    }
    for (const char *key : {"layer_height", "machine_start_gcode", "filament_notes", "printer_model"}) {
        INFO(key);
        CHECK_FALSE(is_shared_copy_excluded_key(key));
    }
}

TEST_CASE("The G-code settings block carries no printer identity", "[Config][PrinterIdentity][gcode_dump]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    for (const std::string &key : printer_identity_keys())
        config.set_key_value(key, new ConfigOptionString("MADEUP-" + key));

    Print print;
    Model model;
    Test::init_print({Test::TestMesh::cube_20x20x20}, print, model, config);
    // The print itself has the values: the block leaves them out, they were not lost before it.
    REQUIRE(print.full_print_config().opt_string("flashforge_serial_number") == "MADEUP-flashforge_serial_number");

    std::string dump;
    GCode::append_full_config(print, dump);
    REQUIRE(dump.find("; layer_height = ") != std::string::npos);
    CHECK(dump.find("MADEUP-") == std::string::npos);
    for (const std::string &key : printer_identity_keys()) {
        INFO(key);
        CHECK(dump.find("; " + key + " = ") == std::string::npos);
    }
}
