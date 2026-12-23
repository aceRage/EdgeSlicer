// The layer time speed smoothing reads the limits of the filament that prints, also before the first tool change
// inside a layer: the print's first tool command goes straight to the file, past that stage.
#include <catch2/catch.hpp>

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// A wide foot with a thin post on it: long layers next to short ones, so every mode has layers to change.
TriangleMesh foot_with_post()
{
    TriangleMesh mesh(make_cube(24., 24., 4.));
    TriangleMesh post(make_cube(10., 10., 8.));
    post.translate(7.f, 7.f, 0.f);
    mesh.merge(post);
    return mesh;
}

DynamicPrintConfig two_filament_config(const std::string &mode, const std::string &max_volumetric_speeds)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#00FF00" };
    config.set_deserialize_strict({
        { "single_extruder_multi_material",   1 },
        { "enable_prime_tower",               0 },
        { "enable_support",                   0 },
        { "skirt_loops",                      0 },
        { "brim_type",                        "no_brim" },
        { "machine_start_gcode",              "" },
        { "use_relative_e_distances",         1 },
        { "layer_time_speed_smoothing",       mode },
        { "layer_time_speed_max_variation",   10 },
        { "layer_time_speed_max_speedup",     100 },
        { "slow_down_for_layer_cooling",      "0,0" },
        { "slow_down_layer_time",             "0,0" },
        { "slow_down_min_speed",              "10,10" },
        { "filament_max_volumetric_speed",    max_volumetric_speeds },
    });
    return config;
}

// The highest flow (mm3/s) each tool prints a line at, above the first layer.
std::map<int, double> peak_flow(const std::string &gcode, const DynamicPrintConfig &config)
{
    std::map<int, double> out;
    int                   tool = 0;
    GCodeReader           reader;
    reader.apply_config(config);
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string cmd(line.cmd());
        if (cmd.size() == 2 && cmd[0] == 'T')
            tool = cmd[1] - '0';
        if (cmd != "G1" || ! line.has_e() || line.e() <= 0.f)
            return;
        const double length = line.dist_XY(self);
        const double f      = line.has_f() ? line.f() : self.f();
        // The E words are rounded, which shows on very short lines.
        if (length > 2. && self.z() > 0.3f)
            out[tool] = std::max(out[tool], line.e() * M_PI / 4. * 1.75 * 1.75 / length * f / 60.);
    });
    return out;
}

} // namespace

TEST_CASE("Layer time smoothing keeps the flow limit of a one-filament print on the second filament", "[LayerTimeSpeedSmoothing][FirstFilament]")
{
    auto slice_on_filament_2 = [](const std::string &mode, const std::string &limits) {
        DynamicPrintConfig config = two_filament_config(mode, limits);
        config.set_deserialize_strict({ { "wall_filament", 2 }, { "sparse_infill_filament", 2 }, { "solid_infill_filament", 2 } });
        const std::string gcode = Test::slice({ foot_with_post() }, config);
        // The premise: one tool command, before the first layer.
        REQUIRE(gcode.find("\nT1") != std::string::npos);
        REQUIRE(gcode.find("\nT1") == gcode.rfind("\nT1"));
        const std::map<int, double> flow = peak_flow(gcode, config);
        REQUIRE(flow.size() == 1);
        REQUIRE(flow.count(1) == 1);
        return flow.at(1);
    };
    // The slow filament's limit holds next to a fast filament 1.
    CHECK(slice_on_filament_2("off", "50,4") <= 4.1);
    CHECK(slice_on_filament_2("speed_up_all", "50,4") <= 4.1);
    // A fast filament is not held back by a slow filament 1.
    const double off = slice_on_filament_2("off", "4,50");
    CHECK(off > 4.5);
    CHECK(slice_on_filament_2("speed_up_all", "4,50") > 1.3 * off);
}

TEST_CASE("Layer time smoothing takes each object's own filament when printing by object", "[LayerTimeSpeedSmoothing][FirstFilament]")
{
    auto slice_by_object = [](const std::string &mode) {
        DynamicPrintConfig config = two_filament_config(mode, "50,4");
        config.set_deserialize_strict({ { "print_sequence", "by object" } });
        Print print;
        Model model;
        // The slow filament prints the first object, the fast one the second.
        for (const int filament : { 2, 1 }) {
            ModelObject *object = model.add_object();
            object->name        = "object" + std::to_string(filament);
            object->add_volume(foot_with_post());
            object->add_instance()->set_offset(Vec3d(filament == 2 ? 50. : 150., 100., 0.));
            object->config.set("extruder", filament);
            object->ensure_on_bed();
        }
        print.apply(model, config);
        print.set_status_silent();
        const std::string gcode = Test::gcode(print);
        REQUIRE(gcode.find("\nT1") < gcode.find("\nT0"));
        return peak_flow(gcode, config);
    };
    const std::map<int, double> off = slice_by_object("off");
    const std::map<int, double> on  = slice_by_object("speed_up_all");
    REQUIRE(off.size() == 2);
    REQUIRE(on.size() == 2);
    CHECK(on.at(1) <= 4.1);
    CHECK(on.at(0) > 1.3 * off.at(0));
}

TEST_CASE("Layer time smoothing gives a manual filament change the same speeds as a tool command", "[LayerTimeSpeedSmoothing][ManualFilamentChange]")
{
    const std::string mode = GENERATE(std::string("speed_up_exclude_outer"), std::string("speed_up_all"), std::string("slow_down"));
    CAPTURE(mode);
    // The walls on a fast filament, the infill on a slow one: two changes per layer.
    const DynamicPrintConfig config = [&mode]() {
        DynamicPrintConfig out = two_filament_config(mode, "50,4");
        out.set_deserialize_strict({ { "wall_filament", 1 }, { "sparse_infill_filament", 2 }, { "solid_infill_filament", 2 } });
        // As on the shipped presets with manual filament change.
        out.set_key_value("change_filament_gcode", new ConfigOptionString("M600"));
        return out;
    }();

    // The lines from the first layer on, with the manual change comments as tool commands.
    auto slice = [&config](bool manual) {
        DynamicPrintConfig full = config;
        full.set_key_value("manual_filament_change", new ConfigOptionBool(manual));
        std::string       gcode   = Test::slice({ foot_with_post() }, full);
        const std::string comment = "\n; MANUAL_TOOL_CHANGE T";
        size_t            changes = 0;
        for (size_t pos = gcode.find(comment); pos != std::string::npos; pos = gcode.find(comment, pos)) {
            gcode.replace(pos, comment.size(), "\nT");
            ++changes;
        }
        CHECK((changes > 20) == manual);
        const size_t begin = gcode.find("LAYER_CHANGE");
        const size_t end   = gcode.rfind("LAYER_CHANGE");
        REQUIRE(begin < end);
        return gcode.substr(begin, end - begin);
    };
    const std::string manual = slice(true);
    // In brackets, or a failure prints both files.
    CHECK((manual == slice(false)));
    if (mode != "slow_down") {
        const std::map<int, double> flow = peak_flow(manual, config);
        REQUIRE(flow.count(1) == 1);
        CHECK(flow.at(1) <= 4.1);
    }
}
