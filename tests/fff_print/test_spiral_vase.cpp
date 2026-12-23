// Port of OrcaSlicer #17054 (tests/fff_print/test_spiral_vase.cpp): a filament change in spiral
// vase mode must print its layer flat and resume the spiral above it. The G-code path is already
// in Edge (9db74c05c0 / Orca #8404); this test locks it in. Edge has no shared multifilament_config()
// helper, so the one below matches tests/fff_print/test_painted_vase.cpp.

#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::WithinAbs;

namespace {

DynamicPrintConfig multifilament_config(unsigned int filaments, std::initializer_list<ConfigBase::SetDeserializeItem> extra)
{
    static const char *palette[] = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    std::string diameters, colours, flush;
    for (unsigned int i = 0; i < filaments; ++i) {
        diameters += (i ? "," : "") + std::string("1.75");
        colours   += (i ? ";" : "") + std::string(palette[i % 4]);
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
    config.set_deserialize_strict(
        { { "filament_colour", colours }, { "flush_volumes_matrix", flush }, { "single_extruder_multi_material", "1" } });
    config.set_deserialize_strict(extra);
    return config;
}

} // namespace

// SpiralVase rewrites every Z move of a layer it spirals, so a lift in the filament change G-code
// once drove the nozzle down into the print (#8387). The layer holding the change must stay flat.
TEST_CASE("A filament change in spiral vase mode prints its layer flat and the spiral resumes above it",
          "[SpiralVase][Regression]")
{
    const DynamicPrintConfig config = multifilament_config(2, {
        { "spiral_mode",           1 },
        { "sparse_infill_density", "0%" },
        { "wall_loops",            1 },
        { "top_shell_layers",      0 },
        { "skirt_loops",           0 },
        { "brim_type",             "no_brim" },
        { "layer_change_gcode",    "G92 E0\n" },
        // Lift and leave the print, as a change macro that purges elsewhere does.
        { "change_filament_gcode", "G1 Z{max_layer_z + 3} F600\nG1 X5 Y5 F3000\n" },
    });
    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    CustomGCode::Info &ticks = model.plates_custom_gcodes[model.curr_plate_index];
    ticks.mode = CustomGCode::MultiAsSingle; // a one-filament plate, as the layer slider stores it
    ticks.gcodes.push_back({ 5.0, CustomGCode::ToolChange, 2, "", "" });
    print.apply(model, print.full_print_config());
    const std::string out = gcode(print);

    // The Z of each extrusion after the change, grouped by layer, the change layer first.
    std::vector<std::vector<double>> layers;
    bool                             changed = false;
    GCodeReader                      reader;
    reader.apply_config(print.config());
    reader.parse_buffer(out, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.cmd() == "T1") {
            changed = true;
            layers.emplace_back();
        } else if (changed && line.comment().substr(0, 2) == "Z:")
            layers.emplace_back();
        else if (changed && line.extruding(self) && line.dist_XY(self) > 0)
            layers.back().push_back(line.new_Z(self));
    });
    REQUIRE(changed);
    REQUIRE(layers.size() > 2);

    const std::vector<double> &change_layer = layers.front();
    REQUIRE_FALSE(change_layer.empty());
    CHECK_THAT(change_layer.front(), WithinAbs(5.0, 1e-6));
    for (double z : change_layer)
        CHECK_THAT(z, WithinAbs(change_layer.front(), 1e-6));

    const std::vector<double> &next_layer = layers[1];
    REQUIRE_FALSE(next_layer.empty());
    CHECK(next_layer.back() > next_layer.front()); // spiralling again

    double last_z = change_layer.front();
    for (const std::vector<double> &layer : layers)
        for (double z : layer) {
            CHECK(z >= last_z - 1e-6);
            last_z = z;
        }
}
