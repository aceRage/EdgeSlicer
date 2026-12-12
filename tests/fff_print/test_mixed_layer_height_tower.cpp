// Mixed layer heights with a prime tower, PR 1 (tests/design_mixed_layer_heights_tower.md): a plate tower over objects
// whose layer heights differ follows the finest object's layers; another object's layer between two tower layers prints
// its tool changes on the tower layer below (ToolOrdering::fill_wipe_tower_partitions()). The v1 exclusions keep the
// old refusal, each with its reason.
#include <catch2/catch.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::WithinAbs;

namespace {

// The prime tower plate of test_wipe_tower.cpp (wipe_tower_prime_config) with `filaments` filaments, 0.2 mm first layer.
DynamicPrintConfig mixed_tower_config(const char *tower_type, int filaments = 2)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("flush_multiplier", new ConfigOptionFloat(0.3));
    config.set_num_extruders(filaments);
    config.set_num_filaments(filaments);
    static const char *colours[] = {"#FF0000", "#0000FF", "#00FF00", "#FFFF00"};
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(size_t(filaments), 1.75);
    config.option<ConfigOptionStrings>("filament_colour")->values  = std::vector<std::string>(colours, colours + filaments);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(size_t(filaments), 0.4);
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = {15.};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.set_deserialize_strict({
        {"skirt_loops", "0"},
        {"brim_type", "no_brim"},
        {"machine_start_gcode", ""},
        {"machine_end_gcode", ""},
        {"wipe_tower_wall_type", "rectangle"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"min_layer_height", "0.07"},
        {"gcode_flavor", "klipper"},
        {"wipe_tower_type", tower_type},
        {"enable_filament_ramming", "0"},
        {"prime_tower_per_object", "0"},
    });
    return config;
}

// init_print stamps every volume with extruder 1; the feature filaments go on after it (see test_wipe_tower.cpp).
void set_object_filaments(ModelObject *object, int wall, int infill)
{
    for (ModelConfigObject *config : {&object->config, &object->volumes.front()->config}) {
        config->set("wall_filament", wall);
        config->set("outer_wall_filament", wall);
        config->set("sparse_infill_filament", infill);
        config->set("solid_infill_filament", infill);
        config->set("top_surface_filament", infill);
        config->set("bottom_surface_filament", infill);
    }
    object->volumes.front()->config.set("extruder", 0);
}

struct PlateObject
{
    double height;
    double layer_height;
    int    wall   = 2;
    int    infill = 1;
};

// 20 mm square cubes, one per entry, each with its own layer_height. Applies the plate; slicing is up to the caller.
void apply_plate(Print &print, Model &model, const DynamicPrintConfig &config, const char *tower_type, const std::vector<PlateObject> &objects)
{
    std::vector<TriangleMesh> meshes;
    for (const PlateObject &object : objects)
        meshes.emplace_back(make_cube(20., 20., object.height));
    init_print(std::move(meshes), print, model, config);
    REQUIRE(model.objects.size() == objects.size());
    for (size_t i = 0; i < objects.size(); ++i) {
        set_object_filaments(model.objects[i], objects[i].wall, objects[i].infill);
        model.objects[i]->config.set("layer_height", objects[i].layer_height);
    }
    print.is_BBL_printer() = std::string(tower_type) == "type1";
    print.apply(model, config);
}

std::string slice_plate(Print &print, Model &model, const DynamicPrintConfig &config, const char *tower_type, const std::vector<PlateObject> &objects)
{
    apply_plate(print, model, config, tower_type, objects);
    REQUIRE(print.has_wipe_tower());
    {
        const StringObjectException error = print.validate_wipe_tower_layering();
        INFO("layering error: " << error.string);
        REQUIRE(error.string.empty());
    }
    std::string out;
    REQUIRE_NOTHROW(out = gcode(print));
    REQUIRE_FALSE(out.empty());
    return out;
}

const std::vector<LayerTools> &layer_tools(const Print &print) { return print.wipe_tower_data().tool_ordering.layer_tools(); }

size_t count_joined_layers(const Print &print)
{
    size_t joined = 0;
    for (const LayerTools &lt : layer_tools(print))
        joined += lt.joins_wipe_tower_layer_below() ? 1 : 0;
    return joined;
}

// The print_z of each layer that starts a tower layer (has one and does not join the one below).
std::vector<double> tower_layer_zs(const Print &print)
{
    std::vector<double> zs;
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower && ! lt.joins_wipe_tower_layer_below())
            zs.emplace_back(lt.print_z);
    return zs;
}

// Z of every extruding XY move inside a prime tower feature block of the G-code.
std::vector<double> tower_extrusion_z(const std::string &gcode)
{
    std::vector<double> zs;
    bool                in_tower = false;
    GCodeReader         parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (raw.rfind(";TYPE:", 0) == 0 || raw.rfind("; FEATURE: ", 0) == 0)
            in_tower = raw.find("Prime tower") != std::string_view::npos;
        else if (in_tower && line.extruding(self) && (line.has_x() || line.has_y()))
            zs.emplace_back(self.z());
    });
    return zs;
}

// Filament changes the tool ordering asks for, layer by layer (the first load is not a change).
size_t ordering_tool_changes(const Print &print)
{
    size_t       changes = 0;
    unsigned int current = (unsigned int) -1;
    for (const LayerTools &lt : layer_tools(print))
        for (unsigned int extruder : lt.extruders) {
            if (current != (unsigned int) -1 && extruder != current)
                ++changes;
            current = extruder;
        }
    return changes;
}

// Filament changes the tower planned.
size_t planned_tool_changes(const Print &print)
{
    size_t changes = 0;
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (tcr.initial_tool >= 0 && tcr.new_tool >= 0 && tcr.initial_tool != tcr.new_tool)
                ++changes;
    return changes;
}

// "T<n>" lines of the G-code that select another tool than the last one.
size_t gcode_tool_changes(const std::string &gcode)
{
    size_t             changes = 0;
    int                last    = -1;
    std::istringstream stream(gcode);
    for (std::string line; std::getline(stream, line);) {
        if (line.size() < 2 || line[0] != 'T' || ! std::isdigit(static_cast<unsigned char>(line[1])))
            continue;
        const int tool = std::atoi(line.c_str() + 1);
        if (last >= 0 && tool != last)
            ++changes;
        last = tool;
    }
    return changes;
}

double object_top(const Print &print, double layer_height)
{
    for (const PrintObject *object : print.objects())
        if (std::abs(object->slicing_parameters().layer_height - layer_height) < 1e-6 && ! object->layers().empty())
            return object->layers().back()->print_z;
    return 0.;
}

} // namespace

TEST_CASE("Objects of 0.12 and 0.20 mm layers validate and slice with a prime tower", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    // The finest object is not the first one: the tower still follows it.
    slice_plate(print, model, config, tower_type, {{6., 0.20}, {6., 0.12}});
    CHECK(print.wipe_tower_mixed_layering());
    REQUIRE_THAT(print.wipe_tower_mixed_layering_height(), WithinAbs(0.12, 1e-9));
    const StringObjectException error = print.validate();
    INFO("validate: " << error.string);
    CHECK(error.string.empty());
}

TEST_CASE("The tower layers follow the finest object's grid while it prints", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{6., 0.12}, {6., 0.20}});

    const double fine_top = object_top(print, 0.12);
    REQUIRE(fine_top > 5.);
    size_t checked = 0;
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower || lt.joins_wipe_tower_layer_below() || lt.wipe_tower_partitions == 0)
            continue;
        if (lt.print_z < 0.2 + 1e-3 || lt.print_z > fine_top - 0.12 - 1e-3)
            continue;
        INFO("tower layer at " << lt.print_z);
        CHECK_THAT(lt.wipe_tower_layer_height, WithinAbs(0.12, 1e-4));
        ++checked;
    }
    CHECK(checked > 30);
    CHECK(count_joined_layers(print) > 0);
}

TEST_CASE("A joined layer sits less than the finest height above its tower layer and the tower prints only at tower Zs", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {{6., 0.12}, {6., 0.20}});

    REQUIRE(count_joined_layers(print) > 0);
    for (const LayerTools &lt : layer_tools(print))
        if (lt.joins_wipe_tower_layer_below()) {
            INFO("joined layer at " << lt.print_z << " onto the tower layer at " << lt.wipe_tower_print_z);
            CHECK(lt.print_z - lt.wipe_tower_print_z < 0.12);
            CHECK(lt.print_z - lt.wipe_tower_print_z > 0.);
        }

    const std::vector<double> tower_z = tower_layer_zs(print);
    const std::vector<double> zs      = tower_extrusion_z(out);
    REQUIRE_FALSE(zs.empty());
    size_t off_layer = 0;
    for (double z : zs)
        if (std::none_of(tower_z.begin(), tower_z.end(), [z](double t) { return std::abs(z - t) < 0.002; })) {
            UNSCOPED_INFO("tower extrusion at Z " << z);
            ++off_layer;
        }
    CHECK(off_layer == 0);
}

TEST_CASE("Tool changes in the G-code are the ones planned on a mixed layer height plate", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    const int   filaments  = GENERATE(2, 3, 4);
    CAPTURE(tower_type, filaments);
    const DynamicPrintConfig config = mixed_tower_config(tower_type, filaments);
    Print print;
    Model model;
    const int coarse_wall   = filaments >= 3 ? 3 : 2;
    const int coarse_infill = filaments >= 4 ? 4 : 1;
    const std::string out = slice_plate(print, model, config, tower_type,
                                        {{4., 0.12, 2, 1}, {4., 0.20, coarse_wall, coarse_infill}});

    REQUIRE(print.wipe_tower_mixed_layering());
    const size_t ordered = ordering_tool_changes(print);
    CHECK(ordered > 0);
    CHECK(planned_tool_changes(print) == ordered);
    // Type 2 writes a T<n> per change (Type 1 on a Bambu printer changes through M620/M621 blocks).
    if (std::string(tower_type) == "type2")
        CHECK(gcode_tool_changes(out) == ordered);
}

TEST_CASE("Three unrelated layer heights keep every tower layer between the finest height and the nozzle maximum", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{6., 0.12}, {6., 0.15}, {6., 0.28}});

    // Nozzle maximum: max_layer_height 0 = 0.75 x the 0.4 nozzle.
    const double cap      = 0.3;
    const double fine_top = object_top(print, 0.12);
    REQUIRE(fine_top > 5.);
    REQUIRE(count_joined_layers(print) > 0);
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower || lt.joins_wipe_tower_layer_below() || lt.print_z < 0.2 + 1e-3)
            continue;
        INFO("tower layer at " << lt.print_z << " height " << lt.wipe_tower_layer_height);
        CHECK(lt.wipe_tower_layer_height <= cap + 1e-4);
        // The printer's minimum always holds; the finest height wherever all three objects still print.
        CHECK(lt.wipe_tower_layer_height >= 0.07 - 1e-4);
        if (lt.print_z < fine_top - 0.3)
            CHECK(lt.wipe_tower_layer_height >= 0.12 - 2e-4);
    }
}

TEST_CASE("Above a short fine object the tower goes back to the coarse object's layers", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{2., 0.12}, {6., 0.20}});

    const double fine_top = object_top(print, 0.12);
    REQUIRE(fine_top > 1.5);
    REQUIRE(fine_top < 2.5);
    size_t checked = 0;
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower || lt.wipe_tower_partitions == 0 || lt.print_z < fine_top + 0.41)
            continue;
        INFO("tower layer at " << lt.print_z);
        CHECK_FALSE(lt.joins_wipe_tower_layer_below());
        CHECK_THAT(lt.wipe_tower_layer_height, WithinAbs(0.20, 1e-4));
        ++checked;
    }
    CHECK(checked > 10);
}

TEST_CASE("Objects of one layer height keep their tower layers", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{6., 0.20}, {4., 0.20}});

    CHECK_FALSE(print.wipe_tower_mixed_layering());
    CHECK(count_joined_layers(print) == 0);
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower)
            continue;
        INFO("tower layer at " << lt.print_z);
        CHECK(lt.wipe_tower_layer_ends);
        CHECK_THAT(lt.wipe_tower_print_z, WithinAbs(lt.print_z, 1e-9));
        if (lt.print_z > 0.2 + 1e-3)
            CHECK_THAT(lt.wipe_tower_layer_height, WithinAbs(0.20, 1e-4));
    }
}

TEST_CASE("Each v1 exclusion still refuses a prime tower over different layer heights", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = mixed_tower_config(tower_type);
    std::vector<PlateObject> objects   = {{6., 0.12}, {6., 0.20}};
    std::string              opt_key;
    bool                     variable  = false;
    std::string              exclusion = GENERATE("first layer", "raft", "variable layer height", "nozzle sizes", "no sparse layers",
                                                  "smooth timelapse", "mixed filament", "by object");
    CAPTURE(exclusion);
    if (exclusion == "first layer") {
        config.set_deserialize_strict({{"initial_layer_print_height", "0"}});
        opt_key = "initial_layer_print_height";
    } else if (exclusion == "raft") {
        config.set_deserialize_strict({{"raft_layers", "2"}});
        opt_key = "raft_layers";
    } else if (exclusion == "variable layer height") {
        variable = true;
        opt_key  = "layer_height";
    } else if (exclusion == "nozzle sizes") {
        config.option<ConfigOptionFloats>("nozzle_diameter")->values = {0.4, 0.6};
        opt_key = "layer_height";
    } else if (exclusion == "no sparse layers") {
        config.set_deserialize_strict({{"wipe_tower_no_sparse_layers", "1"}});
        opt_key = "wipe_tower_no_sparse_layers";
    } else if (exclusion == "smooth timelapse") {
        config.set_deserialize_strict({{"timelapse_type", "1"}});
        opt_key = "timelapse_type";
    } else if (exclusion == "mixed filament") {
        MixedFilamentManager mgr;
        mgr.add_custom_filament(1, 2, 30, {"#FF0000", "#0000FF"});
        config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
        objects[1].wall = 3; // the mixed row after the 2 physical filaments
        opt_key = "layer_height";
    } else if (exclusion == "by object") {
        config.set_deserialize_strict({{"print_sequence", "by object"}});
        opt_key = "print_sequence";
    }

    Print print;
    Model model;
    std::vector<TriangleMesh> meshes;
    for (const PlateObject &object : objects)
        meshes.emplace_back(make_cube(20., 20., object.height));
    init_print(std::move(meshes), print, model, config);
    for (size_t i = 0; i < objects.size(); ++i) {
        set_object_filaments(model.objects[i], objects[i].wall, objects[i].infill);
        model.objects[i]->config.set("layer_height", objects[i].layer_height);
    }
    if (variable)
        model.objects[0]->layer_height_profile.set({0., 0.12, 3., 0.12, 3., 0.08, 6., 0.08});
    print.is_BBL_printer() = std::string(tower_type) == "type1";
    print.apply(model, config);

    if (! print.has_wipe_tower()) {
        // The configuration turned the plate tower off (by object): nothing to refuse.
        SUCCEED("no plate tower");
        return;
    }
    CHECK_FALSE(print.wipe_tower_mixed_layering());
    const StringObjectException error = print.validate_wipe_tower_layering();
    INFO("error: " << error.string);
    REQUIRE_FALSE(error.string.empty());
    CHECK(error.opt_key == opt_key);
}

TEST_CASE("A prime tower per object keeps slicing objects of different layer heights", "[WipeTower][MixedLayerHeights]")
{
    // Per-object towers never ran the plate-wide check: the plate keeps no plate tower and the new rule never runs.
    DynamicPrintConfig config = mixed_tower_config("type2");
    config.set_deserialize_strict({{"print_sequence", "by object"}, {"prime_tower_per_object", "1"}});
    Print print;
    Model model;
    apply_plate(print, model, config, "type2", {{6., 0.12}, {6., 0.20}});
    CHECK_FALSE(print.has_wipe_tower());
    CHECK_FALSE(print.wipe_tower_mixed_layering());
}
