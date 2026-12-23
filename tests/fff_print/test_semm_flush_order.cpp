// Port of OrcaSlicer #18418 (tests/fff_print/test_multifilament.cpp): a SEMM printer whose firmware purges the
// flush length on each filament change, with or without a Type 2 prime tower that only primes, orders each layer's
// filaments by the flush matrix. Edge has no shared multifilament_config / object-overrides harness, so both are
// inlined here (same pattern as test_first_filament_toolchange.cpp / test_tower_only_flush.cpp).
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

#include <cmath>
#include <initializer_list>
#include <regex>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

DynamicPrintConfig multifilament_config(unsigned int filaments, std::initializer_list<ConfigBase::SetDeserializeItem> extra)
{
    static const char *palette[] = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    std::string diameters, colours, flush;
    for (unsigned int i = 0; i < filaments; ++i) {
        diameters += (i ? "," : "") + std::string("1.75");
        colours += (i ? ";" : "") + std::string(palette[i % 4]);
        for (unsigned int j = 0; j < filaments; ++j)
            flush += ((i || j) ? "," : "") + std::string(i == j ? "0" : "280");
    }
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "filament_diameter", diameters } });
    config.set_num_filaments(filaments);
    const auto &defaults = FullPrintConfig::defaults();
    for (const char *key : { "filament_type", "filament_vendor", "filament_start_gcode", "nozzle_temperature",
                             "nozzle_temperature_initial_layer" })
        static_cast<ConfigOptionVectorBase *>(config.option(key, true))->resize(filaments, defaults.option(key));
    config.set_deserialize_strict({ { "filament_colour", colours }, { "flush_volumes_matrix", flush } });
    config.set_deserialize_strict(extra);
    return config;
}

// One box per filament so every layer prints all four. Object extruder set after add (Edge init_print has no overrides).
std::string slice_four_filament_boxes(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    for (int box_index = 1; box_index <= 4; ++box_index) {
        TriangleMesh box = make_cube(10., 10., 3.);
        box.translate(20.f * float(box_index), 20.f, 0.f);
        ModelObject *object = model.add_object();
        object->name        = "box" + std::to_string(box_index);
        object->add_volume(std::move(box));
        object->config.set("extruder", box_index);
        object->add_instance();
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

} // namespace

// A single extruder multi-material printer whose firmware purges the flush length it gets on each filament change,
// with or without a prime tower that only primes, orders each layer's filaments by those flush volumes.
TEST_CASE("Filament order follows the flush volumes when the firmware purges", "[MultiFilament][Orca18418]")
{
    const bool prime_tower = GENERATE(false, true);
    CAPTURE(prime_tower);
    // 30 mm3 along the cycle 1 -> 3 -> 2 -> 4 -> 1, 300 mm3 between any other two filaments.
    const std::vector<unsigned int> next_in_cycle = { 2, 3, 1, 0 };
    const double                    cycle_flush  = 30.;
    DynamicPrintConfig              config       = multifilament_config(4, {
        { "flush_volumes_matrix", "0,300,30,300,"
                                  "300,0,300,30,"
                                  "300,30,0,300,"
                                  "30,300,300,0" },
        { "flush_multiplier", "1" },
        { "single_extruder_multi_material", 1 },
        { "purge_in_prime_tower", 0 },
        { "enable_prime_tower", prime_tower },
        { "wipe_tower_type", "type2" },
        { "prime_tower_width", 35 },
        { "wipe_tower_x", 120 },
        { "wipe_tower_y", 120 },
        { "gcode_flavor", "klipper" },
        { "skirt_loops", 0 },
        { "brim_type", "no_brim" },
        { "change_filament_gcode", "T[next_extruder] PURGE_LENGTH=[flush_length]\n" },
    });

    const std::string gcode = slice_four_filament_boxes(config);
    CHECK((gcode.find("; CP TOOLCHANGE START") != std::string::npos) == prime_tower);

    // Per layer, the filaments loaded and the flush length of each; the first entry holds what precedes the first layer.
    std::vector<std::vector<std::pair<unsigned int, double>>> layer_changes(1);
    const std::regex                                          change_line("T(\\d+) PURGE_LENGTH=(\\S+)");
    std::istringstream                                        lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        std::smatch match;
        if (line.rfind(";LAYER_CHANGE", 0) == 0 || line == "; CHANGE_LAYER")
            layer_changes.emplace_back();
        else if (std::regex_match(line, match, change_line))
            layer_changes.back().emplace_back(unsigned(std::stoul(match[1].str())), std::stod(match[2].str()));
    }
    REQUIRE(layer_changes.size() > 3);
    REQUIRE_FALSE(layer_changes[1].empty());

    // After the first layer, whose order is chosen separately, each layer loads the other three filaments along the
    // cycle from the one the nozzle holds: 3 changes of 30 mm3, each a flush length of 30 mm3 over the filament area.
    unsigned int held_filament = layer_changes[1].back().first;
    size_t       changes       = 0;
    double       flush_length  = 0.;
    for (size_t layer = 2; layer < layer_changes.size(); ++layer) {
        INFO("layer " << layer);
        std::vector<unsigned int> expected;
        for (unsigned int filament = next_in_cycle[held_filament]; filament != held_filament;
             filament              = next_in_cycle[filament])
            expected.push_back(filament);
        std::vector<unsigned int> loaded;
        for (const auto &[filament, length] : layer_changes[layer]) {
            loaded.push_back(filament);
            flush_length += length;
        }
        CHECK(loaded == expected);
        changes += loaded.size();
        if (!loaded.empty())
            held_filament = loaded.back();
    }
    const double diameter      = config.opt_float("filament_diameter", 0);
    const double filament_area = 0.25 * PI * diameter * diameter;
    CHECK_THAT(flush_length, WithinAbs(changes * cycle_flush / filament_area, 1e-3 * double(changes)));
}
