// A project whose flushing volume table (flush_volumes_matrix) covers fewer filaments than it prints with. The GUI makes
// the table fit when it loads a project; the command line passed it on as it was, and the filament order solver read past
// the table's end on a layer that prints fewer filaments than the one before it (the filament in hand was not checked).
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

DynamicPrintConfig three_filament_config(const std::vector<double> &flush_table, bool prime_tower)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "filament_diameter", "1.75,1.75,1.75" } });
    config.set_num_filaments(3);
    const auto &defaults = FullPrintConfig::defaults();
    for (const char *key : { "filament_type", "filament_vendor", "filament_start_gcode", "nozzle_temperature",
                             "nozzle_temperature_initial_layer" })
        static_cast<ConfigOptionVectorBase *>(config.option(key, true))->resize(3, defaults.option(key));
    config.set_deserialize_strict({
        { "filament_colour", "#FF0000;#00FF00;#0000FF" },
        { "flush_multiplier", "1" },
        { "single_extruder_multi_material", 1 },
        { "purge_in_prime_tower", prime_tower },
        { "enable_prime_tower", prime_tower },
        { "wipe_tower_type", "type2" },
        { "prime_tower_width", 60 },
        { "wipe_tower_x", 100 },
        { "wipe_tower_y", 100 },
        { "gcode_flavor", "klipper" },
        { "skirt_loops", 0 },
        { "brim_type", "no_brim" },
        { "change_filament_gcode", "T[next_extruder] PURGE_LENGTH=[flush_length]\n" },
    });
    config.option<ConfigOptionFloats>("flush_volumes_matrix", true)->values = flush_table;
    return config;
}

struct Sliced
{
    std::string         gcode;
    std::vector<double> table; // what the slice read
};

// Three boxes, one per filament, 4, 2 and 1 mm tall: the layers above 1 and 2 mm print one filament less than the layer
// below them, which ends with the filament that is gone.
Sliced slice_stepped_boxes(const DynamicPrintConfig &config)
{
    Print        print;
    Model        model;
    const double heights[] = { 4., 2., 1. };
    for (int i = 0; i < 3; ++i) {
        TriangleMesh box = make_cube(10., 10., heights[i]);
        box.translate(20.f * float(i + 1), 20.f, 0.f);
        ModelObject *object = model.add_object();
        object->name        = "box" + std::to_string(i + 1);
        object->add_volume(std::move(box));
        object->config.set("extruder", i + 1);
        object->add_instance();
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    Sliced result;
    result.gcode = Test::gcode(print);
    result.table = print.config().flush_volumes_matrix.values;
    return result;
}

// Tool changes with their flush length, in order.
std::vector<std::string> tool_changes(const std::string &gcode)
{
    std::vector<std::string> changes;
    const std::regex         line_form("T\\d+ PURGE_LENGTH=\\S+");
    std::istringstream       lines(gcode);
    for (std::string line; std::getline(lines, line);)
        if (std::regex_match(line, line_form))
            changes.push_back(line);
    return changes;
}

} // namespace

TEST_CASE("A flushing volume table for fewer filaments than the plate prints is completed", "[MultiFilament][ShortFlushTable]")
{
    const bool prime_tower = GENERATE(false, true);
    CAPTURE(prime_tower);
    const auto check_same = [prime_tower](const std::vector<double> &short_table, const std::vector<double> &full_table) {
        Sliced completed;
        REQUIRE_NOTHROW(completed = slice_stepped_boxes(three_filament_config(short_table, prime_tower)));
        const Sliced full = slice_stepped_boxes(three_filament_config(full_table, prime_tower));
        CHECK(completed.table == full_table);
        CHECK(full.table == full_table);
        const std::vector<std::string> changes = tool_changes(completed.gcode);
        CHECK(changes.size() > 5);
        CHECK(changes == tool_changes(full.gcode));
        // The first line loads the empty nozzle; no change after it goes out without a flush.
        REQUIRE_FALSE(changes.empty());
        const auto flush_length = [](const std::string &change) { return std::stod(change.substr(change.find('=') + 1)); };
        CHECK(flush_length(changes.front()) == 0.);
        for (size_t i = 1; i < changes.size(); ++i) {
            CAPTURE(i, changes[i]);
            CHECK(flush_length(changes[i]) > 0.);
        }
    };
    const std::vector<double> gui_default = { 0, 280, 280, 280, 0, 280, 280, 280, 0 };

    SECTION("one filament") { check_same({ 0 }, gui_default); }
    SECTION("empty") { check_same({}, gui_default); }
    SECTION("two filaments") { check_same({ 0, 111, 222, 0 }, { 0, 111, 280, 222, 0, 280, 280, 280, 0 }); }
}

TEST_CASE("A flushing volume table that covers the filaments reaches the slice unchanged", "[MultiFilament][ShortFlushTable]")
{
    // Three rows for three filaments, and the 4 x 4 default.
    for (const std::vector<double> &table : { std::vector<double>{ 0, 101, 102, 103, 0, 105, 106, 107, 0 },
                                              std::vector<double>{ 0, 101, 102, 1, 103, 0, 105, 1, 106, 107, 0, 1, 1, 1, 1, 0 } })
        CHECK(slice_stepped_boxes(three_filament_config(table, false)).table == table);
}
