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
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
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
    // A test mesh instead of the 20 mm square cube (height is then unused).
    bool     use_test_mesh = false;
    TestMesh test_mesh     = TestMesh::cube_20x20x20;
};

// 20 mm square cubes, one per entry, each with its own layer_height. Applies the plate; slicing is up to the caller.
void apply_plate(Print &print, Model &model, const DynamicPrintConfig &config, const char *tower_type, const std::vector<PlateObject> &objects)
{
    std::vector<TriangleMesh> meshes;
    for (const PlateObject &object : objects)
        meshes.emplace_back(object.use_test_mesh ? mesh(object.test_mesh) : make_cube(20., 20., object.height));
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

// Object extrusions (not the tower, not custom G-code) printed away from their layer's Z (";Z:" / "; Z_HEIGHT:"): after a
// purge on the tower layer below, the head has to be back up at the layer before it prints the part.
size_t object_extrusions_off_layer(const std::string &gcode)
{
    size_t      off      = 0;
    double      layer_z  = -1.;
    bool        skip     = true;
    GCodeReader parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (raw.rfind(";Z:", 0) == 0)
            layer_z = std::atof(std::string(raw.substr(3)).c_str());
        else if (raw.rfind("; Z_HEIGHT:", 0) == 0)
            layer_z = std::atof(std::string(raw.substr(11)).c_str());
        else if (raw.rfind(";TYPE:", 0) == 0 || raw.rfind("; FEATURE: ", 0) == 0)
            skip = raw.find("Prime tower") != std::string_view::npos || raw.find("Custom") != std::string_view::npos;
        else if (! skip && layer_z > 0. && line.extruding(self) && (line.has_x() || line.has_y()) && std::abs(self.z() - layer_z) > 0.002) {
            UNSCOPED_INFO("object extrusion at Z " << self.z() << " on the layer at " << layer_z);
            ++off;
        }
    });
    return off;
}

size_t count_occurrences(const std::string &text, const std::string &needle)
{
    size_t count = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++count;
    return count;
}

// Tower tool change blocks the tower generated (priming and the layers' results; Type 1's final purge never reaches
// the G-code).
size_t planned_tower_blocks(const Print &print)
{
    static const std::string start = "; CP TOOLCHANGE START";
    size_t                   count = 0;
    if (print.wipe_tower_data().priming)
        for (const WipeTower::ToolChangeResult &tcr : *print.wipe_tower_data().priming)
            count += count_occurrences(tcr.gcode, start);
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            count += count_occurrences(tcr.gcode, start);
    return count;
}

// Whether each layer changes filament, in the order the tool ordering prints them.
std::vector<bool> layer_changes(const Print &print)
{
    std::vector<bool> out;
    unsigned int      current = (unsigned int) -1;
    for (const LayerTools &lt : layer_tools(print)) {
        bool changes = false;
        for (unsigned int extruder : lt.extruders) {
            if (current != (unsigned int) -1 && extruder != current)
                changes = true;
            current = extruder;
        }
        out.push_back(changes);
    }
    return out;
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
    // And back up: no part of an object is printed at the tower layer's Z of a joined purge.
    CHECK(object_extrusions_off_layer(out) == 0);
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
    // Type 2 writes a T<n> per change (Type 1 on a Bambu printer changes through M620/M621 blocks). Type 1: every tower
    // tool change block the tower generated is in the G-code once, joined layers' blocks included.
    if (std::string(tower_type) == "type2")
        CHECK(gcode_tool_changes(out) == ordered);
    else {
        const size_t planned_blocks = planned_tower_blocks(print);
        CHECK(planned_blocks >= ordered);
        CHECK(count_occurrences(out, "; CP TOOLCHANGE START") == planned_blocks);
    }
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
    size_t checked = 0, band = 0;
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower || lt.wipe_tower_partitions == 0)
            continue;
        if (lt.print_z > fine_top - 1e-3 && lt.print_z < fine_top + 0.41) {
            // The band where the tower leaves the fine grid: printer minimum and nozzle maximum still hold.
            INFO("band layer at " << lt.print_z << " tower layer height " << lt.wipe_tower_layer_height);
            CHECK(lt.wipe_tower_layer_height >= 0.07 - 1e-4);
            CHECK(lt.wipe_tower_layer_height <= 0.3 + 1e-4);
            CHECK(lt.print_z - lt.wipe_tower_print_z < 0.12);
            ++band;
            continue;
        }
        if (lt.print_z < fine_top + 0.41)
            continue;
        INFO("tower layer at " << lt.print_z);
        CHECK_FALSE(lt.joins_wipe_tower_layer_below());
        CHECK_THAT(lt.wipe_tower_layer_height, WithinAbs(0.20, 1e-4));
        ++checked;
    }
    CHECK(checked > 10);
    CHECK(band > 0);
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
    std::string              exclusion = GENERATE("first layer", "raft", "variable layer height", "nozzle sizes", "rack nozzle sizes",
                                                  "no sparse layers", "combine sparse layers", "smooth timelapse", "mixed filament",
                                                  "local z", "by object");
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
    } else if (exclusion == "rack nozzle sizes") {
        // One nozzle_diameter entry and a rack holding another size (the H3C: one entry, nine rack hotends).
        config.option<ConfigOptionFloats>("nozzle_diameter")->values = {0.4};
        config.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter")->values = {"0.4,0.2"};
        opt_key = "layer_height";
    } else if (exclusion == "combine sparse layers") {
        config.set_deserialize_strict({{"wipe_tower_sparse_layers_combination", "1"}});
        opt_key = "wipe_tower_sparse_layers_combination";
    } else if (exclusion == "local z") {
        config.set_deserialize_strict({{"dithering_local_z_mode", "1"}});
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

    CHECK_FALSE(print.wipe_tower_mixed_layering());
    if (exclusion == "by object" && ! print.has_wipe_tower()) {
        // Several objects by object build no plate tower at all: the predicate is false and the refusal never needed.
        CHECK(print.config().print_sequence == PrintSequence::ByObject);
        return;
    }
    // Every other exclusion keeps the plate tower, so the refusal below is really tested.
    REQUIRE(print.has_wipe_tower());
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

TEST_CASE("The nozzle maximum stops a join where the object the tower layer belongs to ends", "[WipeTower][MixedLayerHeights]")
{
    // 0.12 to 1 mm, 0.20 to 1.8 mm, 0.28 to 6 mm. The 0.20 object's top at 1.8 is a tower layer; the 0.28 layer at 1.88
    // is 0.08 above it, under the finest height, but the next layer (2.16) is 0.36 above 1.8, over the 0.3 maximum:
    // 1.88 starts its own tower layer instead of joining.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{1.0, 0.12}, {1.8, 0.20}, {6.0, 0.28}});
    REQUIRE(print.wipe_tower_mixed_layering());

    const LayerTools *capped = nullptr;
    double            below  = 0.;
    double            last_tower_z = 0.;
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower)
            continue;
        if (std::abs(lt.print_z - 1.88) < 1e-3) {
            capped = &lt;
            below  = last_tower_z;
        }
        if (! lt.joins_wipe_tower_layer_below())
            last_tower_z = lt.print_z;
        INFO("layer at " << lt.print_z << " tower layer height " << lt.wipe_tower_layer_height);
        CHECK(lt.wipe_tower_layer_height <= 0.3 + 1e-4);
    }
    REQUIRE(capped != nullptr);
    CHECK_THAT(below, WithinAbs(1.8, 1e-3));
    CHECK_FALSE(capped->joins_wipe_tower_layer_below());
    CHECK_THAT(capped->wipe_tower_layer_height, WithinAbs(0.08, 1e-3));
}

TEST_CASE("A last layer that joins the tower layer below ends the tower and its final purge there", "[WipeTower][MixedLayerHeights]")
{
    // 0.12 to 2.0 mm (top 2.0), 0.21 to 2.1 mm (top 2.09): the last layer, 2.09, joins the tower layer at 2.0.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {{2.0, 0.12}, {2.1, 0.21}});
    REQUIRE(print.wipe_tower_mixed_layering());

    const LayerTools &last = layer_tools(print).back();
    INFO("last layer at " << last.print_z << " on the tower layer at " << last.wipe_tower_print_z);
    REQUIRE(last.has_wipe_tower);
    REQUIRE(last.joins_wipe_tower_layer_below());
    CHECK_THAT(last.wipe_tower_print_z, WithinAbs(2.0, 1e-3));
    if (std::string(tower_type) == "type2") {
        // The final purge sits on the tower's real top, at the tower layer's height.
        CHECK_THAT(print.wipe_tower_data().final_purge_last_z, WithinAbs(last.wipe_tower_print_z, 1e-6));
        CHECK_THAT(print.wipe_tower_data().final_purge_layer_height, WithinAbs(0.12, 1e-4));
    }
    // Nothing of the tower is printed above the tower top plus one tower layer.
    for (double z : tower_extrusion_z(out)) {
        INFO("tower extrusion at Z " << z);
        CHECK(z <= last.wipe_tower_print_z + 0.12 + 2e-3);
    }
}

TEST_CASE("A joined layer that changes no filament leaves the tower layer's finish where it was", "[WipeTower][MixedLayerHeights]")
{
    // A two-colour 0.12 object beside a one-colour 0.20 one: the 0.20 layers between two 0.12 layers join with nothing
    // to change.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {{6., 0.12, 2, 1}, {6., 0.20, 1, 1}});
    REQUIRE(print.wipe_tower_mixed_layering());

    const std::vector<LayerTools> &layers  = layer_tools(print);
    const std::vector<bool>        changes = layer_changes(print);
    size_t                         quiet   = 0;
    bool                           group_changes = false;
    for (size_t i = 0; i < layers.size(); ++i) {
        const LayerTools &lt = layers[i];
        if (! lt.has_wipe_tower)
            continue;
        if (! lt.joins_wipe_tower_layer_below()) {
            group_changes = changes[i];
            continue;
        }
        if (changes[i]) {
            group_changes = true;
            continue;
        }
        ++quiet;
        // The finish stays on a layer of the group that changes, when one did before it.
        if (group_changes) {
            INFO("quiet joined layer at " << lt.print_z);
            CHECK_FALSE(lt.wipe_tower_layer_ends);
        }
    }
    CHECK(quiet > 0);
    CHECK(planned_tool_changes(print) == ordering_tool_changes(print));
    CHECK(object_extrusions_off_layer(out) == 0);
}

TEST_CASE("Supports on their own filament keep the tower rules on a mixed layer height plate", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = mixed_tower_config(tower_type, 3);
    config.set_deserialize_strict({{"enable_support", "1"}, {"support_type", "normal(auto)"}, {"support_filament", "3"},
                                   {"support_interface_filament", "3"}});
    Print print;
    Model model;
    PlateObject overhang{0., 0.20, 2, 1};
    overhang.use_test_mesh = true;
    overhang.test_mesh     = TestMesh::overhang;
    const std::string out = slice_plate(print, model, config, tower_type, {{6., 0.12, 2, 1}, overhang});
    REQUIRE(print.wipe_tower_mixed_layering());

    bool support_filament_used = false;
    for (const LayerTools &lt : layer_tools(print))
        support_filament_used |= std::find(lt.extruders.begin(), lt.extruders.end(), 2u) != lt.extruders.end();
    CHECK(support_filament_used);
    CHECK(planned_tool_changes(print) == ordering_tool_changes(print));
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.has_wipe_tower)
            continue;
        INFO("layer at " << lt.print_z << " tower layer height " << lt.wipe_tower_layer_height);
        CHECK(lt.print_z - lt.wipe_tower_print_z < 0.12);
        if (lt.print_z > 0.2 + 1e-3) {
            CHECK(lt.wipe_tower_layer_height >= 0.07 - 1e-4);
            CHECK(lt.wipe_tower_layer_height <= 0.3 + 1e-4);
        }
    }
    CHECK(object_extrusions_off_layer(out) == 0);
}

TEST_CASE("A multi-nozzle Type 2 printer prints a mixed layer height plate", "[WipeTower][MixedLayerHeights]")
{
    // Not single-extruder multi-material: two nozzles of one size, each filament on its own.
    DynamicPrintConfig config = mixed_tower_config("type2");
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, "type2", {{6., 0.12}, {6., 0.20}});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(count_joined_layers(print) > 0);
    const size_t ordered = ordering_tool_changes(print);
    CHECK(planned_tool_changes(print) == ordered);
    CHECK(gcode_tool_changes(out) == ordered);
    const std::vector<double> tower_z = tower_layer_zs(print);
    size_t                    off     = 0;
    for (double z : tower_extrusion_z(out))
        if (std::none_of(tower_z.begin(), tower_z.end(), [z](double t) { return std::abs(z - t) < 0.002; }))
            ++off;
    CHECK(off == 0);
    CHECK(object_extrusions_off_layer(out) == 0);
}

TEST_CASE("Layer heights that are whole multiples of each other join nothing", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{4., 0.10}, {4., 0.20}});
    CHECK(print.wipe_tower_mixed_layering());
    CHECK(count_joined_layers(print) == 0);
}

TEST_CASE("An i3 traditional timelapse takes one photo on every layer of a mixed layer height plate", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = mixed_tower_config(tower_type);
    config.set_deserialize_strict({{"printer_structure", "i3"}, {"timelapse_type", "0"}});
    config.set_key_value("time_lapse_gcode", new ConfigOptionString("TIMELAPSE_TAKE_FRAME"));
    Print print;
    Model model;
    // The one-colour 0.20 object makes joined layers that change nothing and make no tower visit.
    const std::string out = slice_plate(print, model, config, tower_type, {{4., 0.12, 2, 1}, {4., 0.20, 1, 1}});
    REQUIRE(print.wipe_tower_mixed_layering());
    size_t layers = 0;
    for (const LayerTools &lt : layer_tools(print))
        layers += lt.extruders.empty() ? 0 : 1;
    CHECK(layers > 30);
    CHECK(count_occurrences(out, "\nTIMELAPSE_TAKE_FRAME") == layers);
}

TEST_CASE("The pre-slice tower estimate grows with the number of layer heights", "[WipeTower][MixedLayerHeights]")
{
    CHECK(distinct_layer_heights({}) == 0);
    CHECK(distinct_layer_heights({0.2, 0.2, 0.2 + 1e-7}) == 1);
    CHECK(distinct_layer_heights({0.12, 0.2, 0.12, 0.28}) == 3);

    WipeTowerFootprint plain;
    plain.width = 35.;
    plain.depth = 20.;
    WipeTowerFootprint one = plain;
    scale_wipe_tower_footprint_for_layer_heights(one, 1);
    CHECK_THAT(one.depth, WithinAbs(20., 1e-9));
    WipeTowerFootprint two = plain;
    scale_wipe_tower_footprint_for_layer_heights(two, 2);
    CHECK_THAT(two.depth, WithinAbs(40., 1e-9));
    CHECK_THAT(two.width, WithinAbs(35., 1e-9));
    WipeTowerFootprint rib;
    rib.width = rib.depth = 30.;
    scale_wipe_tower_footprint_for_layer_heights(rib, 4);
    CHECK_THAT(rib.depth, WithinAbs(60., 1e-9));
    CHECK_THAT(rib.width, WithinAbs(60., 1e-9));

    // Print::wipe_tower_data() before slicing: a 0.12 + 0.20 plate is sized twice as deep as the same plate at 0.12.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print mixed, single;
    Model mixed_model, single_model;
    apply_plate(mixed, mixed_model, config, tower_type, {{6., 0.12}, {6., 0.20}});
    apply_plate(single, single_model, config, tower_type, {{6., 0.12}, {6., 0.12}});
    const float mixed_depth  = mixed.wipe_tower_data(2).depth;
    const float single_depth = single.wipe_tower_data(2).depth;
    REQUIRE(single_depth > 0.f);
    CHECK_THAT(double(mixed_depth), WithinAbs(2. * double(single_depth), 1e-3));
}
