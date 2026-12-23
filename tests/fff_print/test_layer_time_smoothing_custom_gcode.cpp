// The layer time speed smoothing never changes a speed in custom G-code: the purge of a filament change, a prime line,
// a layer change, or G-code put in at a height.
#include <catch2/catch.hpp>

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <map>
#include <sstream>
#include <string>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// Every line whose comment has CUSTOM_MARK, with how often it is there.
std::map<std::string, int> marked_lines(const std::string &gcode)
{
    std::map<std::string, int> out;
    std::istringstream         lines(gcode);
    for (std::string line; std::getline(lines, line);)
        // The config block at the end of the file repeats the templates.
        if (line.rfind("G1 ", 0) == 0 && line.find("CUSTOM_MARK") != std::string::npos)
            ++out[line];
    return out;
}

size_t rewritten_layers(const std::string &gcode)
{
    size_t out = 0;
    for (size_t pos = gcode.find("; LAYER_TIME_SPEED_SMOOTH"); pos != std::string::npos; pos = gcode.find("; LAYER_TIME_SPEED_SMOOTH", pos + 1)) {
        const size_t end = gcode.find('\n', pos);
        if (gcode.substr(pos, end - pos).find("factor=1.000") == std::string::npos)
            ++out;
    }
    return out;
}

} // namespace

TEST_CASE("Layer time smoothing leaves the speeds of custom G-code alone", "[LayerTimeSpeedSmoothing][CustomGCode]")
{
    const bool prime_tower = GENERATE(false, true);
    CAPTURE(prime_tower);

    auto slice = [prime_tower](const std::string &mode) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
        config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#00FF00" };
        config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = { 0., 140., 140., 0. };
        config.set_deserialize_strict({
            { "single_extruder_multi_material",   1 },
            { "enable_prime_tower",               prime_tower ? 1 : 0 },
            { "wipe_tower_x",                     "20" },
            { "wipe_tower_y",                     "20" },
            { "enable_support",                   0 },
            { "skirt_loops",                      0 },
            { "brim_type",                        "no_brim" },
            { "use_relative_e_distances",         1 },
            { "wall_filament",                    1 },
            { "sparse_infill_filament",           2 },
            { "solid_infill_filament",            1 },
            { "layer_time_speed_smoothing",       mode },
            { "layer_time_speed_max_variation",   10 },
            { "layer_time_speed_max_speedup",     100 },
            { "layer_time_speed_max_slowdown",    100 },
            { "slow_down_for_layer_cooling",      "0,0" },
            { "slow_down_layer_time",             "0,0" },
            { "slow_down_min_speed",              "0,0" },
            { "filament_max_volumetric_speed",    "50,50" },
        });
        // Purges with and without XY, with speeds that are no whole mm/min either.
        config.set_key_value("machine_start_gcode",      new ConfigOptionString("G1 X1 E1 F1001 ; CUSTOM_MARK start\n"));
        config.set_key_value("change_filament_gcode",
                             new ConfigOptionString("G1 E30 F2000 ; CUSTOM_MARK purge\nT[next_extruder]\nG1 X100 Y90 F9000\n"
                                                    "G1 X105 E20 F1234.5 ; CUSTOM_MARK purge line\nG1 X100 E20 ; CUSTOM_MARK no F\n"));
        config.set_key_value("layer_change_gcode",       new ConfigOptionString("G1 X100 E.5 F1700 ; CUSTOM_MARK layer"));
        config.set_key_value("before_layer_change_gcode", new ConfigOptionString("G1 X101 E.5 F1800 ; CUSTOM_MARK before layer"));
        config.option<ConfigOptionStrings>("filament_start_gcode")->values = { "G1 X102 E.5 F1900 ; CUSTOM_MARK filament start",
                                                                               "G1 X102 E.5 F1900 ; CUSTOM_MARK filament start" };
        config.option<ConfigOptionStrings>("filament_end_gcode")->values   = { "G1 X103 E.5 F2100 ; CUSTOM_MARK filament end",
                                                                               "G1 X103 E.5 F2100 ; CUSTOM_MARK filament end" };

        // A wide foot with a thin post on it: long layers next to short ones, so every mode has layers to change.
        TriangleMesh mesh(make_cube(24., 24., 4.));
        TriangleMesh post(make_cube(12., 12., 8.));
        post.translate(6.f, 6.f, 0.f);
        mesh.merge(post);

        Print print;
        Model model;
        ModelObject *object = model.add_object();
        object->add_volume(mesh);
        object->add_instance()->set_offset(Vec3d(100., 100., 0.));
        object->ensure_on_bed();
        CustomGCode::Info &by_height = model.plates_custom_gcodes[model.curr_plate_index];
        by_height.mode               = CustomGCode::MultiAsSingle;
        by_height.gcodes.push_back({ 3.8, CustomGCode::Custom, 1, "", "G1 X104 E.5 F2200 ; CUSTOM_MARK at a height" });
        print.apply(model, config);
        print.set_status_silent();
        return Test::gcode(print);
    };

    const std::string                off      = slice("off");
    const std::map<std::string, int> expected = marked_lines(off);
    // One line per place, three of the filament change. The line without an F word runs at the speed of the one before it.
    REQUIRE(expected.size() == 9);
    REQUIRE(off.find("_LTSS_") == std::string::npos);
    REQUIRE(expected.count("G1 X105 E20 F1234.5 ; CUSTOM_MARK purge line") == 1);

    for (const std::string mode : { "speed_up_exclude_outer", "speed_up_all", "slow_down" }) {
        CAPTURE(mode);
        const std::string on = slice(mode);
        CHECK(rewritten_layers(on) > 3);
        CHECK(marked_lines(on) == expected);
        // The tags around custom G-code never reach the file.
        CHECK(on.find("_LTSS_") == std::string::npos);
    }
}
