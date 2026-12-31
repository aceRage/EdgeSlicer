#include <catch2/catch.hpp>

#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "gcode_tool_walk.hpp"
#include "test_data.hpp"

#include <cmath>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

// A mixed filament with a pattern per wall ("112,221") keeps the order of its filaments on every layer. A support without a
// filament of its own adds "any filament" (0) to that list. It was dropped only when it stood first, and not on the first
// layer: what stayed became tool 4294967295, and slicing crashed or stopped with an error in the filament start G-code.

namespace {

struct AutoMixesOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    AutoMixesOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~AutoMixesOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

// Two filaments; filament 3 is their mix.
DynamicPrintConfig mix_config(bool one_nozzle, bool tower, int support_filament)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(one_nozzle ? 1 : 2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(one_nozzle ? 1 : 2, 0.4);
    config.set_deserialize_strict({
        { "single_extruder_multi_material", one_nozzle ? "1" : "0" },
        { "flush_volumes_matrix", "0,140,140,0" },
        { "mixed_filament_definitions", "1,2,1,1,50,0,112,221" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "use_relative_e_distances", "1" },
        { "layer_change_gcode", "G92 E0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "enable_support", "1" },
        { "support_type", "normal(auto)" },
        { "enable_prime_tower", tower ? "1" : "0" },
        { "wipe_tower_type", "type2" },
        { "wipe_tower_x", "20" },
        { "wipe_tower_y", "20" },
    });
    config.set_deserialize_strict("support_filament", std::to_string(support_filament));
    config.set_deserialize_strict("support_interface_filament", std::to_string(support_filament));
    return config;
}

void add(Model &model, const char *name, TriangleMesh mesh, double x, int filament)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(std::move(mesh));
    object->config.set("extruder", filament);
    object->add_instance()->set_offset(Vec3d(x, 120., 0.));
    object->ensure_on_bed();
}

// A foot under a wider plate, which needs support from the first layer on.
TriangleMesh plate_on_foot()
{
    TriangleMesh mesh  = make_cube(10., 10., 4.);
    TriangleMesh plate = make_cube(26., 26., 1.);
    plate.translate(-8.f, -8.f, 4.f);
    mesh.merge(plate);
    return mesh;
}

enum class Plate { MixNeedsSupport, SupportBesideMix };

void fill_plate(Model &model, Plate plate)
{
    if (plate == Plate::MixNeedsSupport)
        add(model, "mix", plate_on_foot(), 100., 3);
    else {
        // The second object adds its support behind the mix's filaments.
        add(model, "mix", make_cube(10., 10., 5.), 70., 3);
        add(model, "plain", plate_on_foot(), 120., 1);
    }
}

void apply(Print &print, Model &model, const DynamicPrintConfig &config)
{
    print.apply(model, config);
    print.apply(model, config); // the first call lists the mixed filaments
    REQUIRE(print.validate().string == "");
    print.set_status_silent();
}

// The filaments that print each feature of the objects, by layer.
std::map<std::pair<long, std::string>, std::set<int>> object_filaments(const std::vector<Test::ToolWalkExtrusion> &walk)
{
    std::map<std::pair<long, std::string>, std::set<int>> out;
    for (const Test::ToolWalkExtrusion &e : walk)
        if (e.travels && e.e > 0. && (e.role == "Outer wall" || e.role == "Inner wall"))
            out[{ std::lround(e.layer_z * 1000.), e.role }].insert(e.tool);
    return out;
}

} // namespace

TEST_CASE("A mix with a pattern per wall prints beside support in any filament", "[MixedFilament][ToolOrdering][Support][ToolWalk][slow]")
{
    const AutoMixesOff guard;
    for (const Plate plate : { Plate::MixNeedsSupport, Plate::SupportBesideMix })
        for (const bool one_nozzle : { true, false }) {
            DYNAMIC_SECTION((plate == Plate::MixNeedsSupport ? "the mix needs support" : "an object after the mix needs support")
                            << (one_nozzle ? ", one nozzle" : ", two tools")) {
                // The tools planned for each layer first: a tool that does not exist crashes the export.
                {
                    Model model;
                    Print print;
                    fill_plate(model, plate);
                    apply(print, model, mix_config(one_nozzle, false, 0));
                    print.process();
                    const ToolOrdering ordering(print, (unsigned int) -1, false);
                    size_t             kept_order = 0;
                    for (const LayerTools &lt : ordering) {
                        kept_order += lt.preserve_extruder_order;
                        for (const unsigned int filament : lt.extruders) {
                            INFO("Z " << lt.print_z);
                            REQUIRE(filament < 2);
                        }
                    }
                    REQUIRE(kept_order > 0);
                }
                for (const bool tower : { false, true }) {
                    INFO((tower ? "prime tower" : "no prime tower"));
                    const auto walk = [plate, one_nozzle, tower](int support_filament) {
                        Model model;
                        Print print;
                        fill_plate(model, plate);
                        apply(print, model, mix_config(one_nozzle, tower, support_filament));
                        return Test::walk_tools(Test::gcode(print), 2);
                    };
                    const std::vector<Test::ToolWalkExtrusion> any = walk(0), given = walk(1);
                    size_t support = 0;
                    for (const Test::ToolWalkExtrusion &e : any)
                        support += e.role == "Support" && e.e > 0.;
                    CHECK(support > 0);
                    // The walls keep the pattern's filaments, as with a filament given for the support.
                    const auto walls = object_filaments(any);
                    CHECK(walls == object_filaments(given));
                    std::set<int> used;
                    for (const auto &wall : walls)
                        used.insert(wall.second.begin(), wall.second.end());
                    CHECK(used == std::set<int>{ 0, 1 });
                }
            }
        }
}
