// Mixed layer heights with a prime tower, PR 1-3 (tests/design_mixed_layer_heights_tower.md): a plate tower over objects
// whose layer heights differ follows the finest object's layers; another object's layer between two tower layers prints
// its tool changes on the tower layer below (ToolOrdering::fill_wipe_tower_partitions()). The v1 exclusions keep the
// old refusal, each with its reason.
#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <random>
#include <cctype>
#include <cmath>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCode/MixedLayeringTower.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"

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
        // S3 turned the shared tool pass on by default; the tower ladder tests here test the joins it replaces, and the
        // shared tool pass tests set it themselves (shared_config()).
        {"mixed_layering_shared_pass", "0"},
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
    // The cube's side (mm).
    double   side          = 20.;
    // S2 review (d): a cylinder of this radius (mm) and `height` instead of the cube, when > 0.
    double   cylinder_radius = 0.;
    // PR 3: a variable layer height profile (z0, h0, z1, h1, ...; the last z at the top), or none.
    std::vector<double> profile;
    // PR 3: a height range modifier (bottom, top) with its own layer height, or none (range_height 0).
    double   range_bottom = 0., range_top = 0., range_height = 0.;
    // PR 3 review (b): sunk this far below the bed; a second instance turned this far about Z (degrees; 0: none).
    double   sink = 0.;
    double   second_instance_rotation = 0.;
    // Review (c): placed with its centre here on the bed (init_print arranges around 0, 0), when `placed`.
    bool     placed = false;
    Vec2d    at     = Vec2d::Zero();
};

TriangleMesh plate_mesh(const PlateObject &object)
{
    return object.use_test_mesh          ? mesh(object.test_mesh) :
           object.cylinder_radius > 0. ? make_cylinder(object.cylinder_radius, object.height) :
                                         make_cube(object.side, object.side, object.height);
}

// Square cubes (20 mm unless set), one per entry, each with its own layer_height. Applies the plate; slicing is up to
// the caller.
void apply_plate(Print &print, Model &model, const DynamicPrintConfig &config, const char *tower_type, const std::vector<PlateObject> &objects)
{
    std::vector<TriangleMesh> meshes;
    for (const PlateObject &object : objects)
        meshes.emplace_back(plate_mesh(object));
    init_print(std::move(meshes), print, model, config);
    REQUIRE(model.objects.size() == objects.size());
    for (size_t i = 0; i < objects.size(); ++i) {
        set_object_filaments(model.objects[i], objects[i].wall, objects[i].infill);
        model.objects[i]->config.set("layer_height", objects[i].layer_height);
        if (! objects[i].profile.empty())
            model.objects[i]->layer_height_profile.set(objects[i].profile);
        if (objects[i].range_height > 0.) {
            DynamicPrintConfig range_config;
            range_config.set_key_value("layer_height", new ConfigOptionFloat(objects[i].range_height));
            model.objects[i]->layer_config_ranges[t_layer_height_range{objects[i].range_bottom, objects[i].range_top}].assign_config(
                std::move(range_config));
        }
        if (objects[i].second_instance_rotation != 0.) {
            ModelInstance *copy = model.objects[i]->add_instance(*model.objects[i]->instances.front());
            copy->set_rotation(Z, objects[i].second_instance_rotation * PI / 180.);
            copy->set_offset(X, copy->get_offset(X) + objects[i].side + 15.);
        }
        if (objects[i].placed) {
            ModelInstance *instance = model.objects[i]->instances.front();
            const BoundingBoxf3 box = model.objects[i]->instance_bounding_box(0, false);
            instance->set_offset(X, instance->get_offset(X) + objects[i].at.x() - box.center().x());
            instance->set_offset(Y, instance->get_offset(Y) + objects[i].at.y() - box.center().y());
        }
        if (objects[i].sink > 0.)
            for (ModelInstance *instance : model.objects[i]->instances)
                instance->set_offset(Z, instance->get_offset(Z) - objects[i].sink);
        model.objects[i]->invalidate_bounding_box();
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
    // PR 3: a variable layer height profile is no longer an exclusion; a plate with one still meets the others
    // ("variable, smooth timelapse", "variable, raft").
    std::string              exclusion = GENERATE("first layer", "raft", "nozzle sizes", "rack nozzle sizes",
                                                  "no sparse layers", "combine sparse layers", "smooth timelapse", "mixed filament",
                                                  "local z", "by object", "variable, smooth timelapse", "variable, raft");
    CAPTURE(exclusion);
    if (exclusion == "first layer") {
        config.set_deserialize_strict({{"initial_layer_print_height", "0"}});
        opt_key = "initial_layer_print_height";
    } else if (exclusion == "raft") {
        config.set_deserialize_strict({{"raft_layers", "2"}});
        opt_key = "raft_layers";
    } else if (exclusion == "variable, smooth timelapse") {
        // Both objects at 0.20, one with a variable profile: before PR 3 the "same variable layer height" refusal.
        objects[0].layer_height = 0.20;
        variable = true;
        config.set_deserialize_strict({{"timelapse_type", "1"}});
        opt_key = "timelapse_type";
    } else if (exclusion == "variable, raft") {
        objects[0].layer_height = 0.20;
        variable = true;
        config.set_deserialize_strict({{"raft_layers", "2"}});
        opt_key = "raft_layers";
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
        model.objects[0]->layer_height_profile.set({0., 0.12, 3., 0.12, 4., 0.08, 6., 0.08});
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

// ---------------------------------------------------------------------------------------------------------------------
// PR 2: the pre-slice estimate, the slicing note, the large-tower warning, the Type 2 final purge Z (review (h)).
// ---------------------------------------------------------------------------------------------------------------------

namespace {

MixedLayeringObject replay_object(double layer_height, double height, std::vector<unsigned int> filaments = {0, 1})
{
    return {layer_height, height, std::move(filaments)};
}

// The estimate before slicing and the tower made, of one plate.
struct EstimatedAndMade
{
    WipeTowerFootprint estimate;
    double             made_width = 0.;
    double             made_depth = 0.;
    // S3: the estimate without the shared tool pass (PR 3's), and whether the slice printed the groups.
    WipeTowerFootprint unshared;
    bool               shared_applied = false;
};

// Overshoot allowed of the estimate over the tower made (test 9): never smaller, and at most a third deeper plus 3 mm.
// The estimate is a bound: it charges every filament of an object to each of its layers and rounds each extra tool
// change up by a whole purge row, while the generator lays only the changes the ordering makes; a third covers the
// coarse layers that make no change, 3 mm the rows. A box twice the tower's (the PR 1 stop-gap on three heights, or a
// plate that joins nothing) is outside it.
void check_estimate_bounds_made(const EstimatedAndMade &r)
{
    INFO("estimated " << r.estimate.width << " x " << r.estimate.depth << ", made " << r.made_width << " x " << r.made_depth);
    CHECK(r.estimate.depth >= r.made_depth - 1e-3);
    CHECK(r.estimate.width >= r.made_width - 1e-3);
    CHECK(r.estimate.depth <= r.made_depth * 4. / 3. + 3.);
}

std::vector<std::string> warnings_of(const Print &print, PrintStateBase::SlicingNotificationType id)
{
    std::vector<std::string> out;
    // The tower notes are raised in psWipeTower, the placement check in psSkirtBrim.
    for (PrintStep step : {psWipeTower, psSkirtBrim})
        for (const PrintStateBase::Warning &w : print.step_state_with_warnings(step).warnings)
            if (w.message_id == int(id))
                out.push_back(w.message);
    return out;
}

} // namespace

TEST_CASE("The pre-slice replay counts the tool changes a mixed layer height tower layer holds", "[WipeTower][MixedLayerHeights]")
{
    const DynamicPrintConfig config = mixed_tower_config("type2");
    // One layer height: exactly 1, nothing joined (the estimate is then left exactly as it was).
    CHECK(mixed_layering_purge_factor(config, {replay_object(0.2, 6.), replay_object(0.2, 6.)}) == 1.);
    CHECK(mixed_layering_joined_changes(config, {replay_object(0.2, 6.), replay_object(0.2, 6.)}) == 0);
    CHECK(mixed_layering_purge_factor(config, {replay_object(0.12, 6.)}) == 1.);
    // 0.12 + 0.20, both objects in both filaments: a tower layer holds a fine and a coarse layer, one change each, where
    // the plate at 0.12 alone holds one.
    CHECK_THAT(mixed_layering_purge_factor(config, {replay_object(0.12, 6.), replay_object(0.20, 6.)}), WithinAbs(2., 1e-6));
    // Whole multiples join nothing.
    CHECK(mixed_layering_purge_factor(config, {replay_object(0.10, 4.), replay_object(0.20, 4.)}) == 1.);
    CHECK(mixed_layering_joined_changes(config, {replay_object(0.10, 4.), replay_object(0.20, 4.)}) == 0);
    // Three heights: a tower layer holds one layer of each (design 3.2: worst load 25 against 8.3).
    CHECK_THAT(mixed_layering_purge_factor(config, {replay_object(0.12, 6.), replay_object(0.15, 6.), replay_object(0.28, 6.)}),
               WithinAbs(3., 1e-6));
    // Objects in filaments of their own: two changes each on the tower layer where they meet (4), against the plate at
    // 0.12 that changes three times a layer.
    CHECK_THAT(mixed_layering_purge_factor(config, {replay_object(0.12, 6., {0, 1}), replay_object(0.20, 6., {2, 3})}),
               WithinAbs(4. / 3., 1e-6));
    // A one-colour coarse object: its layer may change once (to its filament), as the fine layer after it.
    CHECK_THAT(mixed_layering_purge_factor(config, {replay_object(0.12, 6., {0, 1}), replay_object(0.20, 6., {0})}),
               WithinAbs(2., 1e-6));
    // The X1C fixture (two 20 mm cubes, 0.12 + 0.20): 66 of the 0.20 cube's 100 layers fall between two 0.12 layers.
    CHECK(mixed_layering_joined_changes(config, {replay_object(0.12, 20.), replay_object(0.20, 20.)}) == 66);
    // Above a short fine object nothing joins: a 2 mm fine object adds no more than the 6 mm one.
    CHECK_THAT(mixed_layering_purge_factor(config, {replay_object(0.12, 2.), replay_object(0.20, 6.)}), WithinAbs(2., 1e-6));
}

TEST_CASE("The pre-slice tower estimate of a plate of one layer height is unchanged", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    const double height    = GENERATE(0.12, 0.20);
    CAPTURE(tower_type, height);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, {{6., height}, {6., height}});
    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.mixed_layering_objects().size() == 2);
    for (const MixedLayeringObject &object : print.mixed_layering_objects())
        CHECK(object.filaments.empty()); // not read: the heights do not differ
    // The estimate of main (no purge factor), field for field.
    const double             top   = unscale_(double(print.objects().front()->size().z()));
    const WipeTowerFootprint plain = estimate_wipe_tower_footprint(print.config(), resolve_wipe_tower_type(print.config()), print.extruders(true),
                                                                   height, top);
    const WipeTowerFootprint now   = print.estimate_plate_wipe_tower_footprint();
    CHECK(now.width == plain.width);
    CHECK(now.depth == plain.depth);
    CHECK(now.brim_width == plain.brim_width);
    CHECK(now.height == plain.height);
    CHECK(double(print.wipe_tower_data(2).depth) == double(float(plain.depth)));
    // A purge factor of exactly 1 is the plain estimate too.
    const WipeTowerFootprint one = estimate_wipe_tower_footprint(print.config(), resolve_wipe_tower_type(print.config()), print.extruders(true),
                                                                 height, top, true, 1.);
    CHECK(one.depth == plain.depth);
    CHECK(one.width == plain.width);
}

TEST_CASE("The pre-slice tower box is not smaller than the tower made on a mixed layer height plate", "[WipeTower][MixedLayerHeights]")
{
    // Test 9 of the design, on the test printer: rectangle walls, single-extruder multi-material, 2 to 4 filaments.
    const char *tower_type = GENERATE("type1", "type2");
    const int   plate      = GENERATE(0, 1, 2, 3);
    CAPTURE(tower_type, plate);
    DynamicPrintConfig       config = mixed_tower_config(tower_type, plate == 2 ? 4 : 2);
    std::vector<PlateObject> objects;
    switch (plate) {
    case 0: objects = {{6., 0.12}, {6., 0.20}}; break;
    case 1: objects = {{6., 0.12}, {6., 0.15}, {6., 0.28}}; break;
    case 2: objects = {{6., 0.12, 2, 1}, {6., 0.20, 4, 3}}; break; // filaments of their own
    case 3: objects = {{6., 0.12, 2, 1}, {6., 0.20, 1, 1}}; break; // a one-colour coarse object
    }
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, objects);
    EstimatedAndMade r;
    r.estimate = print.estimate_plate_wipe_tower_footprint();
    // What validate() and the placement use before slicing.
    CHECK(double(print.wipe_tower_data(2).depth) == double(float(r.estimate.depth)));
    REQUIRE(print.validate_wipe_tower_layering().string.empty());
    REQUIRE_NOTHROW(gcode(print));
    REQUIRE(print.wipe_tower_mixed_layering());
    r.made_width = print.wipe_tower_data().width;
    r.made_depth = print.wipe_tower_data().depth;
    check_estimate_bounds_made(r);
}

namespace {

PresetBundle &mixed_layer_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    auto it = bundles.find(vendor);
    if (it != bundles.end())
        return *it->second;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("mixedlayer_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (! library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto b = std::make_unique<PresetBundle>();
    b->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                     library.get());
    set_data_dir(saved_data_dir);
    return *(bundles[vendor] = std::move(b));
}

struct MixedMachine
{
    const char              *vendor;
    const char              *printer;
    const char              *process;
    std::vector<const char *> filaments;
    Vec2d                     bed_center;
    Vec2d                     tower;
    bool                      bbl;
    std::vector<double>       layer_heights;
    // PR 3: a variable layer height profile per object (for the 6 mm cubes), or none.
    std::vector<std::vector<double>> profiles = {};
};

// The gate's mixed cases (tests/design_mixed_layer_heights_tower.md 5), 6 mm cubes, walls in filament 1, infill in 2.
const MixedMachine MixedX1C{"BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", {"Bambu PLA Basic @BBL X1C", "Bambu PLA Basic @BBL X1C"},
                            {128., 128.}, {30., 200.}, true, {0.12, 0.20}};
const MixedMachine MixedU1{"Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)",
                           {"Generic PLA @U1 0.4 nozzle", "Generic PETG @U1 0.4 nozzle"}, {135., 135.}, {30., 200.}, false, {0.12, 0.20}};
const MixedMachine MixedVoron{"Voron", "Voron 2.4 300 0.4 nozzle", "0.20mm Standard @Voron", {"Generic PLA @System", "Generic PLA @System"},
                              {180., 150.}, {20., 20.}, false, {0.12, 0.15, 0.28}};
const MixedMachine MixedH2D{"BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", {"Bambu PLA Basic @BBL H2D", "Bambu PLA Basic @BBL H2D"},
                            {165., 160.}, {40., 250.}, true, {0.12, 0.20}};

EstimatedAndMade estimate_and_make(const MixedMachine &m)
{
    PresetBundle &b = mixed_layer_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filaments.front(), true));
    b.filament_presets = {m.filaments.front()};
    b.set_num_filaments(unsigned(m.filaments.size()), std::vector<std::string>{"#E01919", "#1943E0"});
    b.filament_presets = std::vector<std::string>(m.filaments.begin(), m.filaments.end());
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        {"enable_prime_tower", "1"},
        {"prime_tower_per_object", "0"},
        {"wipe_tower_x", m.tower.x()},
        {"wipe_tower_y", m.tower.y()},
        {"wipe_tower_rotation_angle", 0},
        {"print_sequence", "by layer"},
    });
    if (std::string(m.vendor) == "Snapmaker")
        cfg.set_deserialize_strict({{"wipe_tower_material_blocks", "1"}});
    if (std::string(m.printer).find("H2D") != std::string::npos)
        cfg.set_deserialize_strict({{"filament_map_mode", "Manual"}, {"filament_map", "1,2"}});

    Model model;
    for (size_t i = 0; i < m.layer_heights.size(); ++i) {
        TriangleMesh cube = mesh(TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.3f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("wall_filament", 1);
        object->config.set("sparse_infill_filament", 2);
        object->config.set("solid_infill_filament", 2);
        object->config.set("layer_height", m.layer_heights[i]);
        if (i < m.profiles.size() && ! m.profiles[i].empty())
            object->layer_height_profile.set(m.profiles[i]);
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(m.bed_center.x() + 30. * (double(i) - 0.5 * double(m.layer_heights.size() - 1)), m.bed_center.y(), 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = m.bbl;
    print.apply(model, cfg);
    REQUIRE(print.has_wipe_tower());
    const StringObjectException error = print.validate();
    INFO("validate: " << error.string);
    REQUIRE(error.string.empty());
    REQUIRE(print.wipe_tower_mixed_layering());
    EstimatedAndMade r;
    r.estimate = print.estimate_plate_wipe_tower_footprint();
    r.unshared = print.estimate_plate_wipe_tower_footprint(false);
    print.set_status_silent();
    print.process();
    r.made_width = print.wipe_tower_data().width;
    r.made_depth = print.wipe_tower_data().depth;
    r.shared_applied = print.wipe_tower_data().tool_ordering.shared_pass().applied;
    INFO("refused: " << print.wipe_tower_data().tool_ordering.shared_pass().refused);
    CHECK_FALSE(warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
    return r;
}

} // namespace

TEST_CASE("The pre-slice tower box is not smaller than the tower made: X1C, U1, Voron and H2D", "[WipeTower][MixedLayerHeights]")
{
    // Test 9 of the design on the gate's printers: X1C 0.12 + 0.20 (Type 1), U1 0.12 + 0.20 PLA + PETG (Type 2, material
    // blocks), Voron 0.12 + 0.15 + 0.28 (Type 2, single-extruder multi-material), H2D 0.12 + 0.20 (two nozzles).
    // S3 (test 13 of the shared tool pass spike): with the key on by default these plates print grouped, and the estimate
    // follows the groups.
    const int machine = GENERATE(0, 1, 2, 3);
    static const MixedMachine *machines[] = {&MixedX1C, &MixedU1, &MixedVoron, &MixedH2D};
    CAPTURE(machines[machine]->printer);
    const EstimatedAndMade r = estimate_and_make(*machines[machine]);
    check_estimate_bounds_made(r);
    WARN(machines[machine]->printer << ": estimated depth " << r.estimate.depth << " (" << r.unshared.depth
                                    << " without the shared tool pass), made " << r.made_depth
                                    << (r.shared_applied ? ", grouped" : ", not grouped"));
    CHECK(r.shared_applied);
    CHECK(r.estimate.depth <= r.unshared.depth + 1e-6);
}

TEST_CASE("A mixed layer height plate gets a note with its extra tool changes", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    {
        Print print;
        Model model;
        slice_plate(print, model, config, tower_type, {{4., 0.12}, {4., 0.20}});
        REQUIRE(print.wipe_tower_mixed_layering());
        const size_t extra = print.mixed_layering_extra_tool_changes();
        CHECK(extra > 0);
        // The replay is a bound of what the ordering makes.
        CHECK(extra <= mixed_layering_joined_changes(config, {replay_object(0.12, 4.), replay_object(0.20, 4.)}));
        const std::vector<std::string> notes = warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges);
        REQUIRE(notes.size() == 1);
        INFO(notes.front());
        CHECK(notes.front().find(" " + std::to_string(extra) + " extra tool changes") != std::string::npos);
        CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringTowerLarge).empty());
        // Ladder L2 (D10): the note names the whole-multiple height that would share every change.
        CHECK(notes.front().find("whole multiples of 0.12 mm") != std::string::npos);
        CHECK(notes.front().find("0.24 mm instead of 0.20 mm") != std::string::npos);
        CHECK(print.mixed_layering_height_hint() == "Layer heights that are whole multiples of 0.12 mm would share every tool change: "
                                                    "0.24 mm instead of 0.20 mm.");
    }
    {
        // The hint is true: at the height it names, no tool change is extra and there is no note.
        Print print;
        Model model;
        slice_plate(print, model, config, tower_type, {{4., 0.12}, {4., 0.24}});
        REQUIRE(print.wipe_tower_mixed_layering());
        CHECK(print.mixed_layering_extra_tool_changes() == 0);
        CHECK(print.mixed_layering_height_hint().empty());
        CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
    }
    {
        // One layer height: no note.
        Print print;
        Model model;
        slice_plate(print, model, config, tower_type, {{4., 0.20}, {4., 0.20}});
        CHECK(print.mixed_layering_extra_tool_changes() == 0);
        CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
    }
    {
        // Whole multiples share every tool change: no note.
        Print print;
        Model model;
        slice_plate(print, model, config, tower_type, {{4., 0.10}, {4., 0.20}});
        REQUIRE(print.wipe_tower_mixed_layering());
        CHECK(print.mixed_layering_extra_tool_changes() == 0);
        CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
    }
}

TEST_CASE("A mixed layer height tower over a fifth of the bed gets a warning", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    const bool  small_bed  = GENERATE(true, false);
    CAPTURE(tower_type, small_bed);
    DynamicPrintConfig config = mixed_tower_config(tower_type);
    // At 5 mm from the corner the tower and its brim stay on a 100 mm bed, where it covers more than a fifth.
    config.set_deserialize_strict({{"wipe_tower_x", "5"}, {"wipe_tower_y", "5"}});
    if (small_bed)
        config.set_deserialize_strict({{"printable_area", "0x0,100x0,100x100,0x100"}});
    Print print;
    Model model;
    PlateObject fine{4., 0.12}, medium{4., 0.15}, coarse{4., 0.28};
    fine.side = medium.side = coarse.side = 8.;
    slice_plate(print, model, config, tower_type, {fine, medium, coarse});
    REQUIRE(print.wipe_tower_mixed_layering());
    const WipeTowerData &data   = print.wipe_tower_data();
    const double         area   = (double(data.width) + 2. * double(data.brim_width)) * (double(data.depth) + 2. * double(data.brim_width));
    const double         bed    = small_bed ? 10000. : 0.;
    const auto           large  = warnings_of(print, PrintStateBase::SlicingMixedLayeringTowerLarge);
    INFO("tower " << data.width << " x " << data.depth << " brim " << data.brim_width << ", area " << area);
    if (small_bed) {
        REQUIRE(tower_flush_tower_too_large(area, bed));
        REQUIRE(large.size() == 1);
        CHECK(large.front().find("different layer heights") != std::string::npos);
    } else {
        CHECK(large.empty());
    }
    // The note comes either way.
    CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges).size() == 1);
}

TEST_CASE("A Precise Z last layer that joins the tower layer below gets the Type 2 final purge on the tower top", "[WipeTower][MixedLayerHeights]")
{
    // Review (h): one layer height, Precise Z; the 6.004 mm cube's top layer joins the tower layer at 6.0.
    DynamicPrintConfig config = mixed_tower_config("type2");
    config.set_deserialize_strict({{"precise_z_height", "1"}});
    Print print;
    Model model;
    slice_plate(print, model, config, "type2", {{6., 0.20}, {6.004, 0.20}});
    REQUIRE_FALSE(print.wipe_tower_mixed_layering());
    const LayerTools *last_active = nullptr;
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower && lt.wipe_tower_partitions > 0)
            last_active = &lt;
    REQUIRE(last_active != nullptr);
    INFO("last active layer " << last_active->print_z << " on the tower layer at " << last_active->wipe_tower_print_z);
    REQUIRE(last_active->joins_wipe_tower_layer_below());
    CHECK_THAT(print.wipe_tower_data().final_purge_last_z, WithinAbs(last_active->wipe_tower_print_z, 1e-6));
    CHECK(print.wipe_tower_data().final_purge_last_z < last_active->print_z - 1e-4);
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 3: variable layer height profiles (and height range modifiers) on a plate tower. The threshold is local: the
// thinnest layer of the objects printing at each Z. Floor (printer minimum) and cap (nozzle maximum) as before.
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// Two profiles for the 6 mm cubes: 0.12 rising to 0.24 then down to 0.08, and 0.25 down to 0.10 then up to 0.20.
const std::vector<double> ProfileA{0., 0.12, 2., 0.12, 4., 0.24, 6., 0.08};
const std::vector<double> ProfileB{0., 0.25, 3., 0.10, 6., 0.20};

PlateObject profiled(double layer_height, const std::vector<double> &profile)
{
    PlateObject object{6., layer_height};
    object.profile = profile;
    return object;
}

// The distinct heights (to 1 um) of an object's layers above the first: shows a profile was really sliced with.
size_t distinct_layer_heights(const PrintObject &object)
{
    std::vector<long> heights;
    for (size_t i = 1; i < object.layers().size(); ++i)
        heights.push_back(std::lround(object.layers()[i]->height * 1000.));
    sort_remove_duplicates(heights);
    return heights.size();
}

// The local threshold as ToolOrdering takes it: from the sliced object layers.
MixedLayeringLocalHeight sliced_local_heights(const Print &print)
{
    MixedLayeringLocalHeight local;
    for (const PrintObject *object : print.objects()) {
        if (object->layers().empty())
            continue;
        std::vector<double> zs;
        for (const Layer *layer : object->layers())
            zs.push_back(layer->print_z);
        local.add_object(object->layers().front()->print_z - object->layers().front()->height, zs);
    }
    return local;
}

// Test 10: every tower layer of a sliced plate keeps the PR 3 rule.
// - A joined layer is less than max(floor, local T) above its tower layer.
// - A tower layer is at least the floor thick, and no thicker than the cap; the floor wins over the cap, so a tower layer
//   after a layer that joined on the floor alone may be over it by less than the floor.
// - A tower layer that could have joined (thinner than the local T) did not because of the cap.
// Returns how many tower layers the cap made (to show the cap branch really ran on a plate).
size_t check_variable_tower_layers(const Print &print, double min_height, double cap, bool expect_t_changes = true)
{
    const MixedLayeringLocalHeight local  = sliced_local_heights(print);
    const std::vector<LayerTools> &layers = layer_tools(print);
    bool                           floor_join = false;
    double                         tower_z    = 0.;
    size_t                         towers = 0, joined = 0, local_t_changes = 0, capped = 0;
    double                         last_t = 0.;
    for (size_t i = 0; i < layers.size(); ++i) {
        const LayerTools &lt = layers[i];
        if (! lt.has_wipe_tower)
            continue;
        const double t = std::max(min_height, local.at(lt.print_z));
        if (last_t > 0. && std::abs(t - last_t) > 1e-6)
            ++local_t_changes;
        last_t = t;
        INFO("layer at " << lt.print_z << ", tower layer " << lt.wipe_tower_print_z << " (" << lt.wipe_tower_layer_height << "), local T " << t);
        if (lt.joins_wipe_tower_layer_below()) {
            const double gap = lt.print_z - lt.wipe_tower_print_z;
            CHECK(gap + EPSILON < t + 1e-9);
            CHECK_THAT(lt.wipe_tower_print_z, WithinAbs(tower_z, 1e-9));
            floor_join = gap + EPSILON < min_height;
            ++joined;
            continue;
        }
        if (lt.print_z > 0.2 + 1e-3 && ! lt.extruders.empty()) {
            CHECK(lt.wipe_tower_layer_height >= min_height - 1e-4);
            CHECK(lt.wipe_tower_layer_height <= cap + (floor_join ? min_height : 0.) + 1e-4);
            if (lt.wipe_tower_layer_height + EPSILON < t) {
                // It did not join although it was within T: the next printing tower layer is over the cap from the tower
                // layer below.
                const LayerTools *next = nullptr;
                for (size_t j = i + 1; j < layers.size() && next == nullptr; ++j)
                    if (layers[j].has_wipe_tower && ! layers[j].extruders.empty())
                        next = &layers[j];
                REQUIRE(next != nullptr);
                CHECK(next->print_z - tower_z > cap + EPSILON);
                ++capped;
            }
            ++towers;
        }
        floor_join = false;
        tower_z    = lt.print_z;
    }
    CHECK(towers > 10);
    CHECK(joined > 0);
    // The threshold really follows the profiles.
    if (expect_t_changes)
        CHECK(local_t_changes > 2);
    return capped;
}

// The G-code side of a joined layer, as PR 1 checks it: tool changes as planned, tower extrusions only at tower layer Zs,
// object extrusions only at their layer's Z.
void check_variable_tower_gcode(const Print &print, const std::string &gcode)
{
    CHECK(planned_tool_changes(print) == ordering_tool_changes(print));
    const std::vector<double> tower_z = tower_layer_zs(print);
    size_t                    off     = 0;
    for (double z : tower_extrusion_z(gcode))
        if (std::none_of(tower_z.begin(), tower_z.end(), [z](double t) { return std::abs(z - t) < 0.002; }))
            ++off;
    CHECK(off == 0);
    CHECK(object_extrusions_off_layer(gcode) == 0);
}

// PR 3 review (b): planned_object_layering(), the GUI's and the CLI's pre-slice path (PartPlate), against the slice.
// Each model object's planned layers are the sliced layers of every PrintObject made from it, its planned profile is the
// one Print reads, and the "differs" test on the planned objects is Print's.
void check_planned_layering(const Print &print, const Model &model)
{
    const std::vector<MixedLayeringObject> print_side = print.mixed_layering_objects();
    REQUIRE(print_side.size() == print.objects().size());
    // As PartPlate asks: every object's profile once one has custom layering.
    const bool any_custom = std::any_of(model.objects.begin(), model.objects.end(),
                                        [](const ModelObject *object) { return object->has_custom_layering(); });
    const double global_layer_height = print.full_print_config().opt_float("layer_height");
    std::vector<MixedLayeringObject> planned_side;
    for (const ModelObject *model_object : model.objects) {
        PlannedObjectLayering planned = planned_object_layering(print.full_print_config(), *model_object, {}, any_custom);
        CHECK(planned.layer_zs.empty() == ! model_object->has_custom_layering());
        size_t print_objects = 0;
        for (size_t i = 0; i < print.objects().size(); ++i) {
            const PrintObject &object = *print.objects()[i];
            if (object.model_object()->id() != model_object->id())
                continue;
            ++print_objects;
            INFO("object " << i);
            if (model_object->has_custom_layering()) {
                REQUIRE(planned.layer_zs.size() == object.layers().size());
                for (size_t k = 0; k < object.layers().size(); ++k)
                    CHECK_THAT(planned.layer_zs[k], WithinAbs(object.layers()[k]->print_z, 1e-6));
            }
            REQUIRE(planned.profile.size() == print_side[i].profile.size());
            for (size_t k = 0; k < planned.profile.size(); ++k)
                CHECK_THAT(planned.profile[k], WithinAbs(print_side[i].profile[k], 1e-9));
        }
        CHECK(print_objects > 0);
        const ConfigOption *own_height   = model_object->config.option("layer_height");
        const double        layer_height = own_height != nullptr ? own_height->getFloat() : global_layer_height;
        planned_side.push_back({layer_height, model_object->max_z(), {}, std::move(planned.layer_zs), std::move(planned.profile)});
    }
    CHECK(mixed_layering_heights_differ(planned_side) == mixed_layering_heights_differ(print_side));
    CHECK(mixed_layering_heights_differ(print_side) == print.wipe_tower_mixed_layering());
}

// Review (c): the tower made, against every object instance's outline.
bool tower_overlaps_an_object(const Print &print)
{
    const WipeTowerData &data = print.wipe_tower_data();
    WipeTowerFootprint   made;
    made.width      = data.width;
    made.depth      = data.depth;
    made.height     = data.height;
    made.brim_width = data.brim_width;
    const Polygon tower = placed_wipe_tower_footprint(print.config(), made,
                                                      Vec2d(print.config().wipe_tower_x.get_at(0), print.config().wipe_tower_y.get_at(0)));
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &instance : object->instances())
            if (! intersection(Polygons{tower}, Polygons{object->model_object()->convex_hull_2d(instance.model_instance->get_matrix())}).empty())
                return true;
    return false;
}

} // namespace

namespace {

// Params for the pure join rule, built by hand (synthetic inputs): floor, cap, plate-wide T, no local T.
MixedLayeringTowerParams join_params(double floor, double cap, double finest)
{
    MixedLayeringTowerParams params;
    params.min_tower_height = floor;
    params.max_layer_height = cap;
    params.finest           = finest;
    return params;
}

// Ladder L1, test 2: the join loop as PR 1 had it inline in ToolOrdering::fill_wipe_tower_partitions() (with PR 3's
// threshold per layer), kept here as the reference the shared function must keep matching.
std::vector<char> reference_joins(const std::vector<MixedLayeringTowerLayer> &layers, const std::vector<double> &thresholds,
                                  double min_tower_layer_height, double max_layer_height)
{
    std::vector<char> joins(layers.size(), 0);
    bool              has_tower               = false;
    double            wipe_tower_print_z_last = 0.;
    for (size_t i = 0; i < layers.size(); ++i) {
        const double join_below_height = std::max(min_tower_layer_height, thresholds[i]);
        bool join = has_tower && layers[i].prints && layers[i].z - wipe_tower_print_z_last + EPSILON < join_below_height;
        if (join && ! (layers[i].z - wipe_tower_print_z_last + EPSILON < min_tower_layer_height)) {
            for (size_t j = i + 1; j < layers.size(); ++j)
                if (layers[j].prints) {
                    if (layers[j].z - wipe_tower_print_z_last > max_layer_height + EPSILON)
                        join = false;
                    break;
                }
        }
        if (join)
            joins[i] = 1;
        else {
            has_tower               = true;
            wipe_tower_print_z_last = layers[i].z;
        }
    }
    return joins;
}

// A generated plate: its merged layers (as ToolOrdering::initialize_layers() merges them) and the params the slice would
// use. 2-4 objects of heights out of a list (some whole multiples of each other, some not), short and tall, some ending
// on a Precise Z sliver; some layers print nothing (support-only layers between object layers); local T on or off.
struct GeneratedPlate
{
    std::vector<MixedLayeringTowerLayer> layers;
    MixedLayeringTowerParams             params;
};

GeneratedPlate generate_plate(unsigned seed, bool local)
{
    std::mt19937                     rng(seed);
    const std::vector<double>        choices = {0.08, 0.10, 0.12, 0.15, 0.16, 0.20, 0.24, 0.28};
    std::uniform_int_distribution<>  objects_dist(2, 4);
    std::uniform_int_distribution<>  height_dist(0, int(choices.size()) - 1);
    std::uniform_real_distribution<> top_dist(0.5, 12.);
    std::uniform_real_distribution<> unit(0., 1.);
    const double                     first = 0.2;
    const int                        n     = objects_dist(rng);
    std::vector<double>              zs;
    double                           finest = 0., coarsest = 0.;
    MixedLayeringLocalHeight         local_height;
    for (int i = 0; i < n; ++i) {
        const double        h   = choices[height_dist(rng)];
        const double        top = top_dist(rng);
        std::vector<double> object_zs{first};
        for (size_t k = 1; first + (double(k) - 0.5) * h < top; ++k)
            object_zs.push_back(first + double(k) * h);
        // A Precise Z object ends at its exact top: a sliver over its last grid layer.
        if (unit(rng) < 0.3 && top > object_zs.back() + 0.01)
            object_zs.push_back(top);
        zs.insert(zs.end(), object_zs.begin(), object_zs.end());
        finest   = finest == 0. ? h : std::min(finest, h);
        coarsest = std::max(coarsest, h);
        local_height.add_object(0., object_zs);
    }
    std::sort(zs.begin(), zs.end());
    zs.erase(std::unique(zs.begin(), zs.end(), [](double a, double b) { return std::abs(a - b) < EPSILON; }), zs.end());
    GeneratedPlate plate;
    for (double z : zs)
        plate.layers.push_back({z, z < first + EPSILON || unit(rng) < 0.9});
    const double floors[] = {0.05, 0.07, 0.10};
    plate.params = join_params(floors[seed % 3], std::max(0.24 + 0.04 * double(seed % 3), coarsest), finest);
    if (local)
        plate.params.local = std::move(local_height);
    return plate;
}

} // namespace

TEST_CASE("The tower join rule: floor, threshold and cap", "[WipeTower][MixedLayerHeights]")
{
    const MixedLayeringTowerParams params = join_params(0.07, 0.3, 0.12);
    // 0.12 + 0.20 grid points: 0.40 is 0.08 above the tower layer at 0.32 and joins it; 0.44 is a full 0.12 above it.
    CHECK(mixed_layering_tower_joins({{0.2, true}, {0.32, true}, {0.40, true}, {0.44, true}}, params) == std::vector<char>{0, 0, 1, 0});
    // The floor joins whatever the cap says: 0.05 above, the next layer 0.7 above.
    CHECK(mixed_layering_tower_joins({{0.2, true}, {0.25, true}, {0.9, true}}, params) == std::vector<char>{0, 1, 0});
    // The cap: 0.08 above (over the floor, under T), but the next layer would be 0.36 above the tower layer.
    CHECK(mixed_layering_tower_joins({{0.2, true}, {0.28, true}, {0.56, true}}, params) == std::vector<char>{0, 0, 0});
    // Only a printing layer joins, and a layer that does not print does not bound the cap.
    CHECK(mixed_layering_tower_joins({{0.2, true}, {0.25, false}}, params) == std::vector<char>{0, 0});
    // 0.28 would join, but the next printing layer (0.6) is 0.4 above the tower layer at 0.2: no join. The layer at 0.45,
    // which prints nothing, is not the one that counts.
    CHECK(mixed_layering_tower_joins({{0.2, true}, {0.28, true}, {0.45, false}, {0.6, true}}, params) == std::vector<char>{0, 0, 0, 0});
    {
        // A local T of 0 (no object prints a layer spanning 0.28) leaves the floor only.
        MixedLayeringTowerParams local = params;
        local.local.add_object(0., {0.2});
        CHECK(local.join_below(0.28) == 0.);
        CHECK(mixed_layering_tower_joins({{0.2, true}, {0.28, true}}, local) == std::vector<char>{0, 0});
    }
    // The first layer never joins.
    CHECK(mixed_layering_tower_joins({{0.01, true}}, params) == std::vector<char>{0});
    CHECK(mixed_layering_tower_joins({}, params).empty());
}

TEST_CASE("The shared tower join rule matches the loop it replaced on generated plates", "[WipeTower][MixedLayerHeights]")
{
    // Ladder L1, test 2: 2-4 heights, short and tall objects, Precise Z slivers, layers that print nothing, local T on
    // and off. The rule moved out of ToolOrdering must answer exactly as the inline loop did.
    for (unsigned seed = 0; seed < 200; ++seed) {
        const bool local = seed % 2 == 1;
        DYNAMIC_SECTION("plate " << seed << (local ? " local T" : " plate-wide T"))
        {
            const GeneratedPlate plate = generate_plate(seed, local);
            std::vector<double>  thresholds;
            for (const MixedLayeringTowerLayer &layer : plate.layers)
                thresholds.push_back(plate.params.join_below(layer.z));
            const std::vector<char> joins = mixed_layering_tower_joins(plate.layers, plate.params);
            CHECK(joins == reference_joins(plate.layers, thresholds, plate.params.min_tower_height, plate.params.max_layer_height));
        }
    }
}

TEST_CASE("The tower join rule keeps its floor, threshold and cap on generated plates", "[WipeTower][MixedLayerHeights]")
{
    size_t joined = 0, floor_joins = 0;
    for (unsigned seed = 0; seed < 200; ++seed) {
        const GeneratedPlate           plate  = generate_plate(seed, seed % 2 == 1);
        const MixedLayeringTowerParams params = plate.params;
        const std::vector<char>        joins  = mixed_layering_tower_joins(plate.layers, params);
        INFO("plate " << seed);
        REQUIRE(joins.size() == plate.layers.size());
        REQUIRE(! joins.empty());
        CHECK(joins.front() == 0);
        double tower_z         = plate.layers.front().z;
        bool   any_floor_join  = false;
        size_t violations      = 0;
        for (size_t i = 1; i < plate.layers.size(); ++i) {
            const MixedLayeringTowerLayer &layer = plate.layers[i];
            const double                   gap   = layer.z - tower_z;
            INFO("layer at " << layer.z << ", tower layer at " << tower_z);
            if (joins[i]) {
                ++joined;
                // Only a printing layer joins, and only under max(floor, T).
                if (! layer.prints)
                    ++violations;
                if (! (gap + EPSILON < std::max(params.min_tower_height, params.join_below(layer.z))))
                    ++violations;
                if (gap + EPSILON < params.min_tower_height) {
                    any_floor_join = true;
                    ++floor_joins;
                }
            } else {
                // A printing layer under the floor always joins.
                if (layer.prints && gap + EPSILON < params.min_tower_height)
                    ++violations;
                // A tower layer over the cap follows a join on the floor, which the cap does not stop.
                if (gap > params.max_layer_height + EPSILON && ! any_floor_join)
                    ++violations;
                tower_z        = layer.z;
                any_floor_join = false;
            }
        }
        CHECK(violations == 0);
    }
    // The generated plates really exercise both kinds of join.
    CHECK(joined > 100);
    CHECK(floor_joins > 0);
}

TEST_CASE("The tower join rule gives one answer and is fast on a tall plate", "[WipeTower][MixedLayerHeights]")
{
    // Ladder L1, test 7: fill_wipe_tower_partitions() runs several times per slice and must get the same answer, and a
    // 300 mm plate of 0.08, 0.12 and 0.28 mm objects (over 5000 tower layers) must cost nothing noticeable.
    std::vector<double> zs;
    for (const double h : {0.08, 0.12, 0.28})
        for (size_t k = 0; 0.2 + double(k) * h < 300.; ++k)
            zs.push_back(0.2 + double(k) * h);
    std::sort(zs.begin(), zs.end());
    zs.erase(std::unique(zs.begin(), zs.end(), [](double a, double b) { return std::abs(a - b) < EPSILON; }), zs.end());
    std::vector<MixedLayeringTowerLayer> layers;
    for (double z : zs)
        layers.push_back({z, true});
    REQUIRE(layers.size() > 5000);
    const MixedLayeringTowerParams params = join_params(0.07, 0.28, 0.08);
    const auto                     start  = std::chrono::steady_clock::now();
    const std::vector<char>        first  = mixed_layering_tower_joins(layers, params);
    const auto                     ms     = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    INFO("joins of " << layers.size() << " layers took " << ms << " ms");
    // Loose: the build slot may be busy. It is a single pass.
    CHECK(ms < 1000);
    CHECK(mixed_layering_tower_joins(layers, params) == first);
    CHECK(mixed_layering_tower_joins(layers, params) == first);
    CHECK(std::count(first.begin(), first.end(), char(1)) > 0);
}

TEST_CASE("Slicing and the pre-slice estimate take the same tower limits from a config", "[WipeTower][MixedLayerHeights]")
{
    // Ladder L1: one params builder. ToolOrdering passes the Print's PrintConfig, the estimate a DynamicPrintConfig; the
    // floor and the cap must come out bit for bit the same.
    DynamicPrintConfig dynamic = DynamicPrintConfig::full_print_config();
    dynamic.set_key_value("nozzle_diameter", new ConfigOptionFloats({0.4, 0.6}));
    dynamic.set_key_value("min_layer_height", new ConfigOptionFloats({0.08, 0.1}));
    dynamic.set_key_value("max_layer_height", new ConfigOptionFloats({0., 0.4}));
    PrintConfig print_config;
    print_config.apply(dynamic, true);
    for (const double coarsest : {0.20, 0.32}) {
        DYNAMIC_SECTION("coarsest " << coarsest)
        {
            const MixedLayeringTowerParams a = mixed_layering_tower_params(print_config, 0.12, coarsest);
            const MixedLayeringTowerParams b = mixed_layering_tower_params(dynamic, 0.12, coarsest);
            CHECK(a.min_tower_height == b.min_tower_height);
            CHECK(a.max_layer_height == b.max_layer_height);
            CHECK(a.finest == b.finest);
            // The thinnest nozzle minimum; the thinnest nozzle maximum (0 = 0.75 x 0.4), raised to the coarsest object.
            CHECK_THAT(a.min_tower_height, WithinAbs(0.08, 1e-12));
            CHECK_THAT(a.max_layer_height, WithinAbs(std::max(0.3, coarsest), 1e-12));
            CHECK(a.on());
            CHECK(a.local.empty());
            CHECK_THAT(a.join_below(5.), WithinAbs(0.12, 1e-12));
        }
    }
    // The hint's limits are the nozzles' own, the strictest across them, and not raised to the objects.
    const auto [lo, hi] = nozzle_layer_height_limits(dynamic);
    CHECK_THAT(lo, WithinAbs(0.1, 1e-12));
    CHECK_THAT(hi, WithinAbs(0.3, 1e-12));
    CHECK_FALSE(mixed_layering_tower_params(print_config, 0., 0.2).on());
}

TEST_CASE("The tower ladder returns each layer's tower layer and the joined tool changes", "[WipeTower][MixedLayerHeights]")
{
    // 0.12 + 0.20 from a 0.2 first layer: 0.40 joins the tower layer at 0.32; 0.60 is 0.04 above 0.56 and joins on the floor.
    const std::vector<MixedLayeringTowerLayer> layers = {{0.20, true, 0}, {0.32, true, 1}, {0.40, true, 2}, {0.44, true, 1},
                                                         {0.56, true, 1}, {0.60, true, 2}, {0.68, true, 1}};
    const MixedLayeringTowerLadder ladder = mixed_layering_tower_ladder(layers, join_params(0.07, 0.3, 0.12));
    CHECK(ladder.joins == std::vector<char>{0, 0, 1, 0, 0, 1, 0});
    CHECK(ladder.joins == mixed_layering_tower_joins(layers, join_params(0.07, 0.3, 0.12)));
    const std::vector<double> z = {0.20, 0.32, 0.32, 0.44, 0.56, 0.56, 0.68};
    const std::vector<double> h = {0.20, 0.12, 0.12, 0.12, 0.12, 0.12, 0.12};
    REQUIRE(ladder.tower_z.size() == layers.size());
    REQUIRE(ladder.tower_height.size() == layers.size());
    for (size_t i = 0; i < layers.size(); ++i) {
        INFO("layer " << i);
        CHECK_THAT(ladder.tower_z[i], WithinAbs(z[i], 1e-9));
        CHECK_THAT(ladder.tower_height[i], WithinAbs(h[i], 1e-9));
    }
    CHECK(ladder.joined_changes == 4);
    // Count-only layers, no volumes: the worst tool changes per mm (3 changes in 0.12 mm).
    CHECK_THAT(mixed_layering_depth_measure(layers, ladder, join_params(0.07, 0.3, 0.12)), WithinAbs(3. / 0.12, 1e-9));
}

TEST_CASE("The tower depth measure sums each block's worst tower layer", "[WipeTower][MixedLayerHeights]")
{
    // Tower layers of 0.2 mm. Filaments 0 and 1 (PLA, block 0) and 2 (PETG, block 1).
    MixedLayeringTowerParams params = join_params(0.07, 0.3, 0.2);
    const std::vector<MixedLayeringTowerLayer> layers = {
        {0.2, true, 0, {}},
        {0.4, true, 2, {{0, 1}, {1, 2}}},
        {0.6, true, 2, {{2, 0}, {0, 2}}},
    };
    const MixedLayeringTowerLadder ladder = mixed_layering_tower_ladder(layers, params);
    REQUIRE(ladder.joins == std::vector<char>{0, 0, 0});
    // No volumes or blocks: every change weighs 1 in one block; the worst layer holds 2 in 0.2 mm.
    CHECK_THAT(mixed_layering_depth_measure(layers, ladder, params), WithinAbs(10., 1e-9));
    // Blocks by the filament loaded: each layer has one PLA and one PETG change: 5 + 5 per mm.
    params.filaments = 3;
    params.category  = {0, 0, 1};
    CHECK_THAT(mixed_layering_depth_measure(layers, ladder, params), WithinAbs(10., 1e-9));
    // Volumes: a heavy change into PETG on one layer, a light one on the other. Each block takes its own worst layer:
    // PLA max(10, 40) / 0.2, PETG max(100, 20) / 0.2.
    params.purge_volume = {0, 10, 20, 40, 0, 100, 40, 10, 0};
    CHECK_THAT(mixed_layering_depth_measure(layers, ladder, params), WithinAbs((40. + 100.) / 0.2, 1e-9));
    // A joined layer adds to the tower layer below, at that layer's height: 0.5 joins 0.4 (the cap holds: 0.6 is 0.2 above).
    const std::vector<MixedLayeringTowerLayer> joined = {
        {0.2, true, 0, {}},
        {0.4, true, 1, {{0, 1}}},
        {0.5, true, 1, {{1, 0}}},
        {0.6, true, 1, {{0, 1}}},
    };
    const MixedLayeringTowerLadder joined_ladder = mixed_layering_tower_ladder(joined, join_params(0.07, 0.3, 0.2));
    REQUIRE(joined_ladder.joins == std::vector<char>{0, 0, 1, 0});
    CHECK(joined_ladder.joined_changes == 1);
    CHECK_THAT(mixed_layering_depth_measure(joined, joined_ladder, join_params(0.07, 0.3, 0.2)), WithinAbs(2. / 0.2, 1e-9));
    // Nothing purged: 0.
    const std::vector<MixedLayeringTowerLayer> none = {{0.2, true, 0, {}}};
    CHECK(mixed_layering_depth_measure(none, mixed_layering_tower_ladder(none, params), params) == 0.);
}

TEST_CASE("A sliced mixed layer height plate has the tower layers of the shared ladder", "[WipeTower][MixedLayerHeights]")
{
    // Ladder L1: ToolOrdering takes its joins, tower Zs and heights from mixed_layering_tower_ladder() with the params of
    // mixed_layering_tower_params(). Rebuilt here from the sliced layers, they must be the ordering's, bit for bit.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {{4., 0.12}, {4., 0.20}});
    REQUIRE(print.wipe_tower_mixed_layering());
    const MixedLayeringTowerParams       params = mixed_layering_tower_params(print.config(), 0.12, 0.20);
    std::vector<MixedLayeringTowerLayer> layers;
    std::vector<const LayerTools *>      tools;
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower) {
            layers.push_back({lt.print_z, ! lt.extruders.empty()});
            tools.push_back(&lt);
        }
    const MixedLayeringTowerLadder ladder = mixed_layering_tower_ladder(layers, params);
    size_t                         joined = 0, off = 0;
    for (size_t i = 0; i < layers.size(); ++i) {
        joined += size_t(ladder.joins[i]);
        if ((ladder.joins[i] != 0) != tools[i]->joins_wipe_tower_layer_below())
            ++off;
        if (ladder.tower_z[i] != tools[i]->wipe_tower_print_z)
            ++off;
        if (ladder.tower_height[i] != tools[i]->wipe_tower_layer_height)
            ++off;
    }
    CHECK(joined > 0);
    CHECK(off == 0);
}

TEST_CASE("The slicing note's whole-multiple layer heights", "[WipeTower][MixedLayerHeights]")
{
    using Pairs = std::vector<std::pair<double, double>>;
    auto check_pairs = [](const Pairs &got, const Pairs &expected) {
        REQUIRE(got.size() == expected.size());
        for (size_t i = 0; i < got.size(); ++i) {
            CHECK_THAT(got[i].first, WithinAbs(expected[i].first, 1e-9));
            CHECK_THAT(got[i].second, WithinAbs(expected[i].second, 1e-9));
        }
    };
    // 0.20 next to 0.12: 0.24 is 0.04 away, 0.12 is 0.08 away.
    check_pairs(mixed_layering_whole_multiples({0.12, 0.20}, 0.07, 0.3), {{0.20, 0.24}});
    // Order and duplicates do not matter.
    check_pairs(mixed_layering_whole_multiples({0.20, 0.12, 0.2000001, 0.12}, 0.07, 0.3), {{0.20, 0.24}});
    // Three heights: each that is not a multiple gets its own, which may be the finest height itself.
    check_pairs(mixed_layering_whole_multiples({0.12, 0.15, 0.28}, 0.07, 0.3), {{0.15, 0.12}, {0.28, 0.24}});
    // A tie goes to the thicker multiple.
    check_pairs(mixed_layering_whole_multiples({0.12, 0.18}, 0.07, 0.3), {{0.18, 0.24}});
    // The cap: 0.24 is over a 0.2 maximum, so 0.12.
    check_pairs(mixed_layering_whole_multiples({0.12, 0.20}, 0.07, 0.2), {{0.20, 0.12}});
    // 0.28 next to 0.08 on a 0.28 maximum: 0.32 is over it, 0.24.
    check_pairs(mixed_layering_whole_multiples({0.08, 0.28}, 0.07, 0.28), {{0.28, 0.24}});
    // No float noise: 3 x 0.08.
    const Pairs noise = mixed_layering_whole_multiples({0.08, 0.25}, 0.07, 0.3);
    REQUIRE(noise.size() == 1);
    CHECK(noise.front().second == 0.24);
    // Whole multiples already share every change: no hint.
    CHECK(mixed_layering_whole_multiples({0.10, 0.20}, 0.07, 0.3).empty());
    CHECK(mixed_layering_whole_multiples({0.12, 0.24, 0.12}, 0.07, 0.3).empty());
    // One height (or none): no hint.
    CHECK(mixed_layering_whole_multiples({0.12}, 0.07, 0.3).empty());
    CHECK(mixed_layering_whole_multiples({}, 0.07, 0.3).empty());
    // No multiple within the limits for one of them: no hint at all.
    CHECK(mixed_layering_whole_multiples({0.12, 0.20}, 0.07, 0.10).empty());
    CHECK(mixed_layering_whole_multiples({0.12, 0.24, 0.20}, 0.13, 0.20).empty());
}

TEST_CASE("The local tower threshold is the thinnest layer printing at a Z", "[WipeTower][MixedLayerHeights]")
{
    MixedLayeringLocalHeight local;
    CHECK(local.empty());
    CHECK(local.at(0.3) == 0.);
    local.add_object(0., {0.2, 0.32, 0.44});
    local.add_object(0., {0.2, 0.4});
    CHECK_FALSE(local.empty());
    CHECK_THAT(local.at(0.1), WithinAbs(0.2, 1e-9));   // both first layers
    CHECK_THAT(local.at(0.32), WithinAbs(0.12, 1e-9));  // the fine layer (0.2, 0.32]
    CHECK_THAT(local.at(0.40), WithinAbs(0.12, 1e-9));  // fine (0.32, 0.44], coarse (0.2, 0.4]
    CHECK_THAT(local.at(0.44), WithinAbs(0.12, 1e-9));  // the coarse object has ended
    CHECK(local.at(0.5) == 0.);                          // nothing prints there
    CHECK(local.at(0.) == 0.);
}

TEST_CASE("The pre-slice replay follows an object's own layers", "[WipeTower][MixedLayerHeights]")
{
    const DynamicPrintConfig config = mixed_tower_config("type2");
    std::vector<double>      fine, coarse;
    for (double z = 0.2; z < 6. + 1e-9; z += 0.1)
        fine.push_back(z);
    for (double z = 0.2; z < 6. + 1e-9; z += 0.2)
        coarse.push_back(z);
    MixedLayeringObject flat = replay_object(0.2, 6.);
    MixedLayeringObject thin = replay_object(0.2, 6.);
    thin.layer_zs            = fine;
    thin.profile             = {0., 0.1, 6., 0.1};
    MixedLayeringObject same = replay_object(0.2, 6.);
    same.layer_zs            = coarse;
    same.profile             = {0., 0.2, 6., 0.2};
    // Its layers are the object's 0.20 grid: nothing differs, nothing changes.
    CHECK_FALSE(mixed_layering_heights_differ({flat, same}));
    CHECK(mixed_layering_purge_factor(config, {flat, same}) == 1.);
    // 0.10 layers beside 0.20 ones of one layer_height: the plate differs. Every 0.20 layer lands on a 0.10 one, so nothing
    // joins, but the tower layers are half as thick as the 0.20 plate the estimate sizes: twice the load.
    CHECK(mixed_layering_heights_differ({flat, thin}));
    CHECK(mixed_layering_joined_changes(config, {flat, thin}) == 0);
    CHECK_THAT(mixed_layering_purge_factor(config, {flat, thin}), WithinAbs(2., 1e-6));
}

TEST_CASE("Two objects with different variable layer heights share a prime tower", "[WipeTower][MixedLayerHeights]")
{
    // Test 10 of the design.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {profiled(0.20, ProfileA), profiled(0.20, ProfileB)});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(print.wipe_tower_mixed_layering_local());
    for (const PrintObject *object : print.objects())
        CHECK(distinct_layer_heights(*object) > 5);
    check_variable_tower_layers(print, 0.07, 0.3);
    check_variable_tower_gcode(print, out);
}

TEST_CASE("A variable layer height object shares a prime tower with a fixed one", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    // Same layer_height (refused before PR 3 as "the same variable layer height"), and another layer_height.
    const double fixed_height = GENERATE(0.20, 0.16);
    CAPTURE(tower_type, fixed_height);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {profiled(0.20, ProfileA), {6., fixed_height}});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(print.wipe_tower_mixed_layering_local());
    const StringObjectException error = print.validate();
    INFO("validate: " << error.string);
    CHECK(error.string.empty());
    check_variable_tower_layers(print, 0.07, 0.3);
    check_variable_tower_gcode(print, out);
    // Ladder L2: a variable layer height profile has no one height to change, so the note names none.
    CHECK(print.mixed_layering_height_hint().empty());
    for (const std::string &note : warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges))
        CHECK(note.find("whole multiples") == std::string::npos);
}

TEST_CASE("A height range modifier shares a prime tower with an object of one layer height", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    PlateObject ranged{6., 0.20};
    ranged.range_bottom = 2.;
    ranged.range_top    = 4.;
    ranged.range_height = 0.12;
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {ranged, {6., 0.20}});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(print.wipe_tower_mixed_layering_local());
    // Inside the range the tower follows its 0.12 layers; below it both objects share their 0.20 layers.
    size_t fine = 0;
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower && ! lt.joins_wipe_tower_layer_below() && lt.print_z > 2.3 && lt.print_z < 3.8) {
            INFO("tower layer at " << lt.print_z);
            CHECK_THAT(lt.wipe_tower_layer_height, WithinAbs(0.12, 1e-4));
            ++fine;
        }
    CHECK(fine > 5);
    for (const LayerTools &lt : layer_tools(print))
        // Below the range both objects print the same 0.20 layers. Above it the ranged object's layers are offset from
        // the other's grid (they resume from the range's last layer), so joins come back there.
        if (lt.has_wipe_tower && lt.print_z < 1.9) {
            INFO("layer at " << lt.print_z);
            CHECK_FALSE(lt.joins_wipe_tower_layer_below());
        }
    check_variable_tower_gcode(print, out);
}

TEST_CASE("Objects with the same variable layer height keep the old tower", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, {profiled(0.20, ProfileA), profiled(0.20, ProfileA)});
    CHECK_FALSE(print.wipe_tower_mixed_layering());
    CHECK_FALSE(print.wipe_tower_mixed_layering_local());
    CHECK(count_joined_layers(print) == 0);
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower) {
            INFO("layer at " << lt.print_z);
            CHECK(lt.wipe_tower_layer_ends);
            CHECK_THAT(lt.wipe_tower_print_z, WithinAbs(lt.print_z, 1e-9));
        }
    // Nothing read for the estimate: the layers do not differ.
    for (const MixedLayeringObject &object : print.mixed_layering_objects())
        CHECK(object.filaments.empty());
}

TEST_CASE("The pre-slice tower box is not smaller than the tower made over variable layer heights", "[WipeTower][MixedLayerHeights]")
{
    const char *tower_type = GENERATE("type1", "type2");
    const int   plate      = GENERATE(0, 1, 2);
    CAPTURE(tower_type, plate);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    std::vector<PlateObject> objects;
    switch (plate) {
    case 0: objects = {profiled(0.20, ProfileA), profiled(0.20, ProfileB)}; break;
    case 1: objects = {profiled(0.20, ProfileA), {6., 0.20}}; break;
    case 2: objects = {{6., 0.12}, profiled(0.20, ProfileB)}; break;
    }
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, objects);
    REQUIRE(print.validate_wipe_tower_layering().string.empty());
    // The estimate reads the layers the profiled objects will print.
    const std::vector<MixedLayeringObject> planned = print.mixed_layering_objects();
    REQUIRE(planned.size() == objects.size());
    EstimatedAndMade r;
    r.estimate = print.estimate_plate_wipe_tower_footprint();
    CHECK(double(print.wipe_tower_data(2).depth) == double(float(r.estimate.depth)));
    REQUIRE_NOTHROW(gcode(print));
    REQUIRE(print.wipe_tower_mixed_layering());
    for (size_t i = 0; i < objects.size(); ++i) {
        if (objects[i].profile.empty()) {
            CHECK(planned[i].layer_zs.empty());
            continue;
        }
        // The planned layers are the ones sliced.
        const PrintObject &object = *print.objects()[i];
        REQUIRE(planned[i].layer_zs.size() == object.layers().size());
        for (size_t k = 0; k < object.layers().size(); ++k)
            CHECK_THAT(planned[i].layer_zs[k], WithinAbs(object.layers()[k]->print_z, 1e-6));
    }
    // The GUI's and the CLI's path (PartPlate) plans the same layers and makes the same "differs" test.
    check_planned_layering(print, model);
    r.made_width = print.wipe_tower_data().width;
    r.made_depth = print.wipe_tower_data().depth;
    check_estimate_bounds_made(r);
    CHECK(warnings_of(print, PrintStateBase::SlicingMixedLayeringTowerPlacement).empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 3 review fixes: one "differs" test for Print and the estimate (a), the planned layers of the GUI path (b), the
// post-slice tower check (c), and the gaps of (f).
// ---------------------------------------------------------------------------------------------------------------------

namespace {

// A 6 mm object at `layer_height` that turns to 0.08 layers at `from` mm (a hand-edited profile).
PlateObject finer_above(double layer_height, double from)
{
    return profiled(layer_height, {0., layer_height, from, layer_height, from, 0.08, 6., 0.08});
}

} // namespace

TEST_CASE("Print and the estimate agree a plate is mixed when a tall object's layers change above a short one", "[WipeTower][MixedLayerHeights]")
{
    // Review (a), direction 1: the tall object turns to 0.08 layers at 4 mm, above the 3 mm object's top. Print finds
    // the profiles differ (4 against 3 in the short one's profile), so the plate is mixed; the estimate used to compare
    // layer Zs over the short object's height only and found nothing.
    const char *tower_type = GENERATE("type1", "type2");
    const int   order      = GENERATE(0, 1, 2);
    CAPTURE(tower_type, order);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    std::vector<PlateObject> objects;
    switch (order) {
    case 0: objects = {finer_above(0.20, 4.), {3., 0.20}}; break;
    case 1: objects = {{3., 0.20}, finer_above(0.20, 4.)}; break;
    case 2: objects = {{3., 0.20}, finer_above(0.20, 4.), {6., 0.20}}; break; // three objects, the short one first
    }
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, objects);
    REQUIRE(print.validate_wipe_tower_layering().string.empty());
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(mixed_layering_heights_differ(print.mixed_layering_objects()));
    EstimatedAndMade r;
    r.estimate = print.estimate_plate_wipe_tower_footprint();
    // The 0.08 layers above 4 mm make the tower layers thinner than the 0.20 plate the estimate sizes.
    CHECK(mixed_layering_purge_factor(print.config(), print.mixed_layering_objects()) > 2.);
    REQUIRE_NOTHROW(gcode(print));
    REQUIRE(print.wipe_tower_mixed_layering());
    r.made_width = print.wipe_tower_data().width;
    r.made_depth = print.wipe_tower_data().depth;
    check_estimate_bounds_made(r);
    check_planned_layering(print, model);
}

TEST_CASE("Print and the estimate agree a plate is not mixed when a short object's profile is the start of a tall one's", "[WipeTower][MixedLayerHeights]")
{
    // Review (a), direction 2: 0.12 layers on a 0.20 first layer, the tall object turning to 0.08 exactly at the short
    // object's top. Its profile starts with the short one's, so Print keeps the old path (main printed this plate); the
    // estimate used to compare layer Zs and found them different.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    // A plain 0.12 object's profile is {0, 0.2, 0.2, 0.2, 0.2, 0.12, 3, 0.12} (the first layer, then its height); the
    // tall one's starts with exactly that.
    apply_plate(print, model, config, tower_type,
                {profiled(0.12, {0., 0.2, 0.2, 0.2, 0.2, 0.12, 3., 0.12, 3., 0.08, 6., 0.08}), {3., 0.12}});
    REQUIRE(print.validate_wipe_tower_layering().string.empty());
    CHECK_FALSE(print.wipe_tower_mixed_layering());
    CHECK_FALSE(mixed_layering_heights_differ(print.mixed_layering_objects()));
    CHECK(mixed_layering_purge_factor(print.config(), print.mixed_layering_objects()) == 1.);
    // The box of main: no purge factor.
    double top = 0.;
    for (const PrintObject *object : print.objects())
        top = std::max(top, unscale_(double(object->size().z())));
    const WipeTowerFootprint plain = estimate_wipe_tower_footprint(print.config(), resolve_wipe_tower_type(print.config()), print.extruders(true),
                                                                   0.12, top);
    CHECK(print.estimate_plate_wipe_tower_footprint().depth == plain.depth);
    REQUIRE_NOTHROW(gcode(print));
    CHECK(count_joined_layers(print) == 0);
    check_planned_layering(print, model);
}

TEST_CASE("The planned layers of the pre-slice estimate are the sliced ones", "[WipeTower][MixedLayerHeights]")
{
    // Review (b): planned_object_layering() takes the slice's own inputs: Z shrinkage compensation, Precise Z, the
    // object's top when it is sunk into the bed, and one set of layers for instances turned about Z.
    const int variant = GENERATE(0, 1, 2, 3);
    CAPTURE(variant);
    DynamicPrintConfig       config = mixed_tower_config("type2");
    std::vector<PlateObject> objects{profiled(0.20, ProfileA), profiled(0.20, ProfileB)};
    switch (variant) {
    case 0: config.set_deserialize_strict({{"filament_shrinkage_compensation_z", "98%,98%"}}); break;
    case 1: config.set_deserialize_strict({{"precise_z_height", "1"}}); break;
    case 2: objects[0].sink = 1.; break; // its profile no longer ends at its top: both sides drop it
    case 3: objects[1].second_instance_rotation = 45.; break;
    }
    Print print;
    Model model;
    apply_plate(print, model, config, "type2", objects);
    REQUIRE(print.validate_wipe_tower_layering().string.empty());
    if (variant == 0)
        CHECK(print.shrinkage_compensation().z() > 1.);
    REQUIRE_NOTHROW(gcode(print));
    check_planned_layering(print, model);
    if (variant == 3) {
        // An instance turned about Z is a PrintObject of its own, sliced over the same layers.
        REQUIRE(print.objects().size() == 3);
    }
}

TEST_CASE("Precise Z keeps the variable layer height tower rules", "[WipeTower][MixedLayerHeights]")
{
    // Review (f): Precise Z with two profiles (slivers join on the floor).
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = mixed_tower_config(tower_type);
    config.set_deserialize_strict({{"precise_z_height", "1"}});
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {profiled(0.20, ProfileA), profiled(0.20, ProfileB)});
    REQUIRE(print.wipe_tower_mixed_layering());
    check_variable_tower_layers(print, 0.07, 0.3);
    check_variable_tower_gcode(print, out);
}

TEST_CASE("Supports on their own filament keep the tower rules beside a variable layer height object", "[WipeTower][MixedLayerHeights]")
{
    // Review (f): support layers on their own Zs; where only a support prints, the threshold is the floor.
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
    PlateObject variable   = profiled(0.20, ProfileA);
    const std::string out  = slice_plate(print, model, config, tower_type, {variable, overhang});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(print.wipe_tower_mixed_layering_local());
    bool support_filament_used = false;
    for (const LayerTools &lt : layer_tools(print))
        support_filament_used |= std::find(lt.extruders.begin(), lt.extruders.end(), 2u) != lt.extruders.end();
    CHECK(support_filament_used);
    check_variable_tower_layers(print, 0.07, 0.3);
    check_variable_tower_gcode(print, out);
}

TEST_CASE("The nozzle maximum stops a join on a variable layer height plate", "[WipeTower][MixedLayerHeights]")
{
    // Review (f) 7: the cap branch on a sliced variable plate. A 3.1 mm object at 0.12 beside a 6 mm one with a 0.28
    // profile: past the fine object's top the threshold is 0.28, and the 0.28 layer 0.20 above the last fine tower layer
    // would leave the next one 0.48 above it, over the 0.3 maximum.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = mixed_tower_config(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, {{3.1, 0.12}, profiled(0.28, {0., 0.28, 6., 0.28})});
    REQUIRE(print.wipe_tower_mixed_layering());
    CHECK(print.wipe_tower_mixed_layering_local());
    // One profile is flat: the threshold changes only where the fine object ends.
    CHECK(check_variable_tower_layers(print, 0.07, 0.3, false) > 0);
    check_variable_tower_gcode(print, out);
}

TEST_CASE("Material blocks and two nozzles over variable layer heights: the pre-slice box is not smaller", "[WipeTower][MixedLayerHeights]")
{
    // Review (f): U1 (Type 2, PLA + PETG material blocks), H2D (two nozzles) and X1C with two profiles.
    const int machine = GENERATE(0, 1, 2);
    MixedMachine m = machine == 0 ? MixedU1 : machine == 1 ? MixedH2D : MixedX1C;
    m.layer_heights = {0.20, 0.20};
    m.profiles      = {ProfileA, ProfileB};
    CAPTURE(m.printer);
    const EstimatedAndMade r = estimate_and_make(m);
    if (machine != 0) {
        check_estimate_bounds_made(r);
        return;
    }
    // Material blocks: never smaller, but up to half as deep again plus 3 mm (measured 66.3 against 45.8 mm, 1.45). The
    // purge factor is the worst tower layer's load over the all-0.20 plate's, and it scales every block; the generator
    // makes each block as deep as its own worst layer, and with PLA and PETG blocks over two profiles those worst layers
    // are not the same tower layer. The plates without blocks stay under a third plus 3 mm.
    INFO("estimated " << r.estimate.width << " x " << r.estimate.depth << ", made " << r.made_width << " x " << r.made_depth);
    CHECK(r.estimate.depth >= r.made_depth - 1e-3);
    CHECK(r.estimate.width >= r.made_width - 1e-3);
    CHECK(r.estimate.depth <= r.made_depth * 1.5 + 3.);
}

TEST_CASE("A tower that overlaps an object after slicing a variable layer height plate gets a warning", "[WipeTower][MixedLayerHeights]")
{
    // Review (c): the conflict checker is off with a variable layer height profile; the tower made is checked against
    // the objects instead.
    const DynamicPrintConfig config = mixed_tower_config("type2");
    std::vector<PlateObject> objects{profiled(0.20, ProfileA), {6., 0.20}};
    objects[0].placed = objects[1].placed = true;
    objects[0].at     = {100., 100.};
    objects[1].at     = {140., 100.};
    // Where it is (15, 15) it touches nothing and is no larger than planned: no warning.
    Print clear;
    Model clear_model;
    slice_plate(clear, clear_model, config, "type2", objects);
    CHECK_FALSE(tower_overlaps_an_object(clear));
    CHECK(warnings_of(clear, PrintStateBase::SlicingMixedLayeringTowerPlacement).empty());
    // The first object where Print placed it (the print's own copy of the model, arranged).
    const PrintObject &first       = *clear.objects().front();
    const BoundingBox  hull        = get_extents(first.model_object()->convex_hull_2d(first.instances().front().model_instance->get_matrix()));
    const Vec2d        over_object = unscale(hull.min) + Vec2d(2., 2.);
    INFO("object from " << unscale(hull.min).transpose() << " to " << unscale(hull.max).transpose());

    DynamicPrintConfig moved = config;
    moved.option<ConfigOptionFloats>("wipe_tower_x")->values = {over_object.x()};
    moved.option<ConfigOptionFloats>("wipe_tower_y")->values = {over_object.y()};
    // The tower dragged onto the object after slicing: only psSkirtBrim runs again, and it checks.
    clear.apply(clear_model, moved);
    REQUIRE_NOTHROW(gcode(clear));
    REQUIRE(clear.wipe_tower_mixed_layering());
    REQUIRE(tower_overlaps_an_object(clear));
    std::vector<std::string> warnings = warnings_of(clear, PrintStateBase::SlicingMixedLayeringTowerPlacement);
    REQUIRE(warnings.size() == 1);
    CHECK_THAT(warnings.front(), Catch::Contains("overlaps"));
    // Sliced there from the start: the same.
    Print print;
    Model model;
    slice_plate(print, model, moved, "type2", objects);
    REQUIRE(tower_overlaps_an_object(print));
    warnings = warnings_of(print, PrintStateBase::SlicingMixedLayeringTowerPlacement);
    REQUIRE(warnings.size() == 1);
    CHECK_THAT(warnings.front(), Catch::Contains("overlaps"));
    // Dragged back: the warning goes with the re-run step.
    clear.apply(clear_model, config);
    REQUIRE_NOTHROW(gcode(clear));
    CHECK(warnings_of(clear, PrintStateBase::SlicingMixedLayeringTowerPlacement).empty());
}

// Shared tool pass, S1 (tests/spike_shared_tool_pass.md): the grouping rule, the clearance test, the "saves a tool
// change" rule, the grouped LayerTools with their member Zs, and the custom G-code mapping. S1 changes no G-code: with
// mixed_layering_shared_pass on, the plate's ordering only plans the groups; the grouped ordering is built when asked for
// (the constructor's apply_shared_pass, which Print never passes in S1).
namespace {

// An object's layers on its own grid: the first layer at `first`, then every `height` up to `top`.
std::vector<double> shared_grid(double first, double height, double top)
{
    std::vector<double> zs;
    for (int k = 0;; ++k) {
        const double z = first + double(k) * height;
        if (z > top + 1e-9)
            break;
        zs.push_back(z);
    }
    return zs;
}

// One Z of an object: an object layer, or a support layer only.
struct SharedZ
{
    double z;
    int    object;
    bool   object_layer;
};

// The printed Zs merged within EPSILON as ToolOrdering merges them, each with its objects; the first is not groupable,
// nor a Z holding support layers only. `span(z)` is T at z.
std::vector<MixedLayeringSharedLayer> shared_layers(std::vector<SharedZ> zs, const std::function<double(double)> &span)
{
    std::sort(zs.begin(), zs.end(), [](const SharedZ &a, const SharedZ &b) { return a.z < b.z; });
    std::vector<MixedLayeringSharedLayer> layers;
    for (size_t i = 0; i < zs.size();) {
        size_t j = i;
        MixedLayeringSharedLayer layer;
        layer.groupable = false;
        for (; j < zs.size() && zs[j].z <= zs[i].z + EPSILON; ++j) {
            layer.objects.push_back(zs[j].object);
            layer.groupable |= zs[j].object_layer;
        }
        layer.z = 0.5 * (zs[i].z + zs[j - 1].z);
        sort_remove_duplicates(layer.objects);
        layer.span_below = span(layer.z);
        layers.push_back(std::move(layer));
        i = j;
    }
    if (! layers.empty())
        layers.front().groupable = false;
    return layers;
}

std::vector<SharedZ> object_zs(const std::vector<std::vector<double>> &objects)
{
    std::vector<SharedZ> zs;
    for (size_t o = 0; o < objects.size(); ++o)
        for (double z : objects[o])
            zs.push_back({z, int(o), true});
    return zs;
}

// The groups of an anchors vector: each a list of indices.
std::vector<std::vector<size_t>> groups_of(const std::vector<size_t> &anchors)
{
    std::vector<std::vector<size_t>> groups;
    for (size_t i = 0; i < anchors.size(); ++i) {
        if (anchors[i] == i)
            groups.push_back({i});
        else
            groups.back().push_back(i);
    }
    return groups;
}

// Checks the rule's invariants for one grouping (spike 2.2); returns the number of groups of more than one Z.
size_t check_shared_groups(const std::vector<MixedLayeringSharedLayer> &layers, const std::vector<size_t> &anchors,
                           const std::function<bool(int, int)> &may_share)
{
    REQUIRE(anchors.size() == layers.size());
    size_t shared = 0, broken = 0;
    for (size_t i = 0; i < anchors.size(); ++i) {
        if (anchors[i] > i)
            ++broken;
        // Groups are runs of consecutive Zs.
        if (anchors[i] != i && anchors[i - 1] != anchors[i])
            ++broken;
        // A Z that is not groupable is alone.
        if (! layers[i].groupable && (anchors[i] != i || (i + 1 < anchors.size() && anchors[i + 1] == i)))
            ++broken;
    }
    for (const std::vector<size_t> &group : groups_of(anchors)) {
        if (group.size() < 2)
            continue;
        ++shared;
        const MixedLayeringSharedLayer &anchor = layers[group.front()];
        std::vector<int>                seen;
        for (size_t k = 0; k < group.size(); ++k) {
            const MixedLayeringSharedLayer &layer = layers[group[k]];
            // Span under the anchor's T.
            if (! (layer.z - anchor.z + EPSILON < anchor.span_below) && k > 0)
                ++broken;
            for (int object : layer.objects) {
                // No object twice.
                if (std::find(seen.begin(), seen.end(), object) != seen.end())
                    ++broken;
                // Every pair of members from different Zs may share.
                for (size_t m = 0; m < k; ++m)
                    for (int other : layers[group[m]].objects)
                        if (! may_share(object, other))
                            ++broken;
            }
            seen.insert(seen.end(), layer.objects.begin(), layer.objects.end());
        }
    }
    CHECK(broken == 0);
    return shared;
}

Polygon shared_square(double x, double y, double side)
{
    return Polygon({Point::new_scale(x, y), Point::new_scale(x + side, y), Point::new_scale(x + side, y + side), Point::new_scale(x, y + side)});
}

// The tower's front edge on the shared tool pass plates (its front left corner at x 15).
constexpr double SharedTowerY = 35.;

DynamicPrintConfig shared_config(const char *tower_type, bool on = true)
{
    DynamicPrintConfig config = mixed_tower_config(tower_type);
    config.set_key_value("mixed_layering_shared_pass", new ConfigOptionBool(on));
    // S2 review (a): objects near the tower group with nothing; keep the tower well clear of the plates here (the cubes
    // stand within y -10 .. 10).
    config.option<ConfigOptionFloats>("wipe_tower_y")->values = {SharedTowerY};
    return config;
}

// Two 20 mm cubes, 6 mm tall, `gap` mm apart, at 0.12 and 0.20 mm layers.
std::vector<PlateObject> shared_pair(double gap, double fine = 0.12, double coarse = 0.20)
{
    PlateObject a{6., fine}, b{6., coarse};
    a.placed = b.placed = true;
    a.at = Vec2d(-10. - 0.5 * gap, 0.);
    b.at = Vec2d(10. + 0.5 * gap, 0.);
    return {a, b};
}

size_t tool_changes_of(const std::vector<LayerTools> &layers)
{
    size_t       changes = 0;
    unsigned int current = (unsigned int) -1;
    for (const LayerTools &lt : layers)
        for (unsigned int extruder : lt.extruders) {
            if (current != (unsigned int) -1 && extruder != current)
                ++changes;
            current = extruder;
        }
    return changes;
}

// Field by field: the layers of two orderings; returns the number of differences.
size_t layer_differences(const std::vector<LayerTools> &a, const std::vector<LayerTools> &b)
{
    if (a.size() != b.size())
        return 1000000;
    size_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const LayerTools &x = a[i], &y = b[i];
        diff += x.print_z != y.print_z;
        diff += x.extruders != y.extruders;
        diff += x.has_object != y.has_object;
        diff += x.has_support != y.has_support;
        diff += x.has_wipe_tower != y.has_wipe_tower;
        diff += x.wipe_tower_partitions != y.wipe_tower_partitions;
        diff += x.wipe_tower_print_z != y.wipe_tower_print_z;
        diff += x.wipe_tower_layer_height != y.wipe_tower_layer_height;
        diff += x.wipe_tower_layer_ends != y.wipe_tower_layer_ends;
        diff += x.member_zs != y.member_zs;
    }
    return diff;
}

bool is_type2(const Print &print) { return print.wipe_tower_type() == WipeTowerType::Type2; }

// The G-code without the lines naming the shared tool pass key (the config block), the "; generated by ... at <time>"
// line (two slices can straddle a second) and the object label ids (ObjectIDs keep counting across Models).
std::string without_shared_key(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        out;
    for (std::string line; std::getline(in, line);)
        if (line.find("mixed_layering_shared_pass") == std::string::npos && line.rfind("; generated by ", 0) != 0 &&
            line.find("label id") == std::string::npos)
            out += line + "\n";
    return out;
}

} // namespace

TEST_CASE("Shared tool pass: 0.12 + 0.20 makes one group per fine layer", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 1 of the spike.
    const std::vector<std::vector<double>> objects{shared_grid(0.2, 0.12, 6.), shared_grid(0.2, 0.20, 6.)};
    const auto layers  = shared_layers(object_zs(objects), [](double) { return 0.12; });
    const auto share   = [](int, int) { return true; };
    const auto anchors = mixed_layering_shared_groups(layers, share);
    check_shared_groups(layers, anchors, share);
    const auto groups = groups_of(anchors);
    CHECK(groups.size() == objects[0].size());
    double widest = 0.;
    size_t off_grid = 0;
    for (const auto &group : groups) {
        // Each group holds exactly one fine layer, and it is the anchor.
        size_t fine = 0;
        for (size_t i : group)
            fine += std::count(layers[i].objects.begin(), layers[i].objects.end(), 0);
        CHECK(fine == 1);
        const auto &anchor = layers[group.front()].objects;
        off_grid += std::find(anchor.begin(), anchor.end(), 0) == anchor.end();
        widest = std::max(widest, layers[group.back()].z - layers[group.front()].z);
    }
    CHECK(off_grid == 0);
    CHECK(widest < 0.08 + 1e-6);
    CHECK(widest > 0.08 - 1e-6);
}

TEST_CASE("Shared tool pass: the grouping rule holds on generated plates", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 2 of the spike: 2-4 objects, fixed or variable heights, support-only Zs, random clearance; the rule's invariants
    // and determinism.
    const unsigned seed = GENERATE(range(1u, 61u));
    CAPTURE(seed);
    std::mt19937                           rng(seed);
    std::uniform_real_distribution<double> unit(0., 1.);
    static const double                    heights[] = {0.08, 0.10, 0.12, 0.15, 0.16, 0.20, 0.24, 0.28};
    const int                              n         = 2 + int(rng() % 3);
    std::vector<std::vector<double>>       objects(static_cast<size_t>(n));
    MixedLayeringLocalHeight               local;
    std::vector<SharedZ>                   zs;
    for (int o = 0; o < n; ++o) {
        const double top      = 2. + 6. * unit(rng);
        const bool   variable = unit(rng) < 0.4;
        const double fixed    = heights[rng() % 8];
        double       z        = 0.2;
        while (z <= top) {
            objects[size_t(o)].push_back(z);
            zs.push_back({z, o, true});
            const double h = variable ? 0.08 + 0.20 * unit(rng) : fixed;
            // Now and then a support layer of its own between two of its layers.
            if (unit(rng) < 0.1)
                zs.push_back({z + 0.5 * h, o, false});
            z += h;
        }
        local.add_object(0., objects[size_t(o)]);
    }
    std::vector<std::vector<char>> share(size_t(n), std::vector<char>(size_t(n), 1));
    for (int a = 0; a < n; ++a)
        for (int b = a + 1; b < n; ++b)
            share[size_t(a)][size_t(b)] = share[size_t(b)][size_t(a)] = unit(rng) < 0.75;
    const auto may_share = [&share](int a, int b) { return share[size_t(a)][size_t(b)] != 0; };
    const auto layers    = shared_layers(zs, [&local](double z) { return local.at(z); });
    const auto anchors   = mixed_layering_shared_groups(layers, may_share);
    check_shared_groups(layers, anchors, may_share);
    // Variable profiles take the local height: a group spans less than T at its anchor, not the plate's finest.
    CHECK(mixed_layering_shared_groups(layers, may_share) == anchors);
}

TEST_CASE("Shared tool pass: a support-only Z between two members splits the group", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 3 of the spike: object 1's support layer at 0.36 lies between the fine 0.32 and its own layer at 0.40.
    const std::vector<SharedZ> zs{{0.20, 0, true}, {0.20, 1, true}, {0.32, 0, true}, {0.36, 1, false}, {0.40, 1, true}, {0.44, 0, true}};
    const auto layers  = shared_layers(zs, [](double) { return 0.12; });
    REQUIRE(layers.size() == 5);
    const auto anchors = mixed_layering_shared_groups(layers, [](int, int) { return true; });
    // 0.32 and 0.36 stay alone; the coarse 0.40 then anchors a pass of its own with the fine 0.44.
    CHECK(anchors == std::vector<size_t>{0, 1, 2, 3, 3});
    // Without it they share one pass.
    const std::vector<SharedZ> plain{{0.20, 0, true}, {0.20, 1, true}, {0.32, 0, true}, {0.40, 1, true}, {0.44, 0, true}};
    CHECK(mixed_layering_shared_groups(shared_layers(plain, [](double) { return 0.12; }), [](int, int) { return true; }) ==
          std::vector<size_t>{0, 1, 1, 3});
}

TEST_CASE("Shared tool pass: objects that may not share are never grouped", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 4 of the spike, the rule's side.
    const std::vector<std::vector<double>> objects{shared_grid(0.2, 0.12, 4.), shared_grid(0.2, 0.20, 4.)};
    const auto layers  = shared_layers(object_zs(objects), [](double) { return 0.12; });
    const auto anchors = mixed_layering_shared_groups(layers, [](int, int) { return false; });
    for (size_t i = 0; i < anchors.size(); ++i)
        CHECK(anchors[i] == i);
    // A third object close to one of them stops only the groups it would join.
    const std::vector<std::vector<double>> three{shared_grid(0.2, 0.12, 2.), shared_grid(0.2, 0.20, 2.), shared_grid(0.2, 0.15, 2.)};
    const auto layers3   = shared_layers(object_zs(three), [](double) { return 0.12; });
    const auto not_with2 = [](int a, int b) { return a != 2 && b != 2; };
    const auto anchors3  = mixed_layering_shared_groups(layers3, not_with2);
    CHECK(check_shared_groups(layers3, anchors3, not_with2) > 0);
}

TEST_CASE("Shared tool pass: the clearance between object footprints", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 4 of the spike, the clearance's side; decision 3.
    CHECK_THAT(mixed_layering_shared_clearance(0.4), WithinAbs(2., 1e-9));
    CHECK_THAT(mixed_layering_shared_clearance(0.8), WithinAbs(2.4, 1e-9));
    const Polygons a{shared_square(0., 0., 20.)};
    // 1 mm apart: too close; 2 mm and 5 mm: clear.
    CHECK_FALSE(mixed_layering_hulls_clear(a, {shared_square(21., 0., 20.)}, 2.));
    CHECK(mixed_layering_hulls_clear(a, {shared_square(22.01, 0., 20.)}, 2.));
    CHECK(mixed_layering_hulls_clear(a, {shared_square(25., 0., 20.)}, 2.));
    // Diagonal: corners 1.41 mm apart.
    CHECK_FALSE(mixed_layering_hulls_clear(a, {shared_square(21., 21., 20.)}, 2.));
    CHECK(mixed_layering_hulls_clear(a, {shared_square(21.5, 21.5, 20.)}, 2.));
    // Touching, and a pin inside a ring (the ring's hull covers its hole).
    CHECK_FALSE(mixed_layering_hulls_clear(a, {shared_square(20., 0., 20.)}, 2.));
    CHECK_FALSE(mixed_layering_hulls_clear(a, {shared_square(9., 9., 2.)}, 2.));
    // Every instance counts: one copy too close is enough.
    CHECK_FALSE(mixed_layering_hulls_clear({shared_square(0., 0., 20.), shared_square(100., 0., 20.)}, {shared_square(50., 0., 20.), shared_square(121., 0., 20.)}, 2.));
    CHECK(mixed_layering_hulls_clear({shared_square(0., 0., 20.), shared_square(100., 0., 20.)}, {shared_square(50., 0., 20.)}, 2.));
}

TEST_CASE("Shared tool pass: the tool change count decides", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Owner D5: group only when it saves a tool change.
    // Two objects on filaments 0 and 1, alternating Zs: one change per Z, one per group.
    const std::vector<std::vector<unsigned int>> both{{0, 1}, {0, 1}, {0, 1}, {0, 1}, {0, 1}};
    MixedLayeringSharedCount                     count = mixed_layering_shared_tool_changes(both, {0, 1, 1, 3, 3});
    CHECK(count.without == 5);
    CHECK(count.with == 3);
    CHECK(count.saves());
    // One filament: nothing to save.
    count = mixed_layering_shared_tool_changes({{0}, {0}, {0}, {0}}, {0, 1, 1, 3});
    CHECK(count.without == 0);
    CHECK(count.with == 0);
    CHECK_FALSE(count.saves());
    // Groups of layers that print one filament: nothing to save either.
    count = mixed_layering_shared_tool_changes({{0, 1}, {1}, {1}, {1}}, {0, 1, 1, 3});
    CHECK(count.without == count.with);
    CHECK_FALSE(count.saves());
    // No groups: the same count.
    count = mixed_layering_shared_tool_changes(both, {0, 1, 2, 3, 4});
    CHECK(count.without == count.with);
}

TEST_CASE("Shared tool pass: which printers may group", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Decision 9.
    CHECK(mixed_layering_shared_printer_ok(1, false, false));
    CHECK(mixed_layering_shared_printer_ok(2, true, false));
    CHECK(mixed_layering_shared_printer_ok(4, false, true));
    CHECK_FALSE(mixed_layering_shared_printer_ok(2, false, false));
}

TEST_CASE("Shared tool pass: with the key on the plate prints the grouped ordering", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S2: the plate's ordering (the tower's and the export's) is the grouped one when it saves tool changes; with the
    // key off it is today's.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print       off, on;
    Model       off_model, on_model;
    slice_plate(off, off_model, shared_config(tower_type, false), tower_type, shared_pair(20.));
    slice_plate(on, on_model, shared_config(tower_type, true), tower_type, shared_pair(20.));
    REQUIRE(on.wipe_tower_mixed_layering());
    CHECK_FALSE(off.wipe_tower_data().tool_ordering.shared_pass().requested);
    const MixedLayeringSharedPlan &plan = on.wipe_tower_data().tool_ordering.shared_pass();
    CHECK(plan.requested);
    INFO("refused: " << plan.refused);
    CHECK(plan.refused.empty());
    CHECK(plan.shared_groups > 0);
    CHECK(plan.model.saves());
    CHECK(plan.applied);
    CHECK(on.wipe_tower_data().tool_ordering.layer_tools().size() == plan.groups);
    CHECK(off.wipe_tower_data().tool_ordering.layer_tools().size() == plan.layers);
    ToolOrdering today(off, (unsigned int) -1, is_type2(off), false);
    CHECK(layer_differences(off.wipe_tower_data().tool_ordering.layer_tools(), today.layer_tools()) == 0);
}

TEST_CASE("Shared tool pass: the grouped ordering has fewer tool changes and finds every member's layer", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print;
    Model model;
    slice_plate(print, model, shared_config(tower_type), tower_type, shared_pair(20.));
    ToolOrdering today(print, (unsigned int) -1, is_type2(print), false);
    ToolOrdering grouped(print, (unsigned int) -1, is_type2(print), true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.built);
    REQUIRE(plan.applied);
    CHECK(plan.without == tool_changes_of(today.layer_tools()));
    CHECK(plan.with == tool_changes_of(grouped.layer_tools()));
    CHECK(plan.with < plan.without);
    CHECK(grouped.layer_tools().size() == plan.groups);
    CHECK(today.layer_tools().size() == plan.layers);
    // Members: ascending, the first the anchor (print_z), less than the finest height wide; the member map finds each.
    size_t shared = 0, broken = 0;
    for (const LayerTools &lt : grouped.layer_tools()) {
        if (! lt.shared_pass()) {
            broken += ! lt.member_zs.empty();
            continue;
        }
        ++shared;
        broken += lt.member_zs.front() != lt.print_z;
        broken += ! std::is_sorted(lt.member_zs.begin(), lt.member_zs.end());
        broken += ! (lt.top_z() - lt.print_z < 0.12 - EPSILON);
        for (const coordf_t z : lt.member_zs)
            broken += &grouped.tools_for_layer(z) != &lt;
    }
    CHECK(broken == 0);
    CHECK(shared == plan.shared_groups);
    // Every object layer is a member of exactly one layer of the grouped ordering.
    size_t found = 0, layers = 0;
    for (const PrintObject *object : print.objects())
        for (const Layer *layer : object->layers()) {
            ++layers;
            const LayerTools &lt = grouped.tools_for_layer(layer->print_z);
            found += std::abs(lt.print_z - layer->print_z) < EPSILON ||
                     std::any_of(lt.member_zs.begin(), lt.member_zs.end(), [&](coordf_t z) { return std::abs(z - layer->print_z) < EPSILON; });
        }
    CHECK(found == layers);
}

TEST_CASE("Shared tool pass: objects too close, or with no filament in common, keep their layers", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 4 of the spike, on a slice: the grouped ordering asked for is today's.
    const char *tower_type = GENERATE("type1", "type2");
    const int   variant    = GENERATE(0, 1, 2);
    CAPTURE(tower_type, variant);
    std::vector<PlateObject> objects = shared_pair(variant == 0 ? 1. : 20.);
    if (variant > 0) {
        // Filament 1 only and filament 2 only, both ways round (the per-object filaments must not depend on the order
        // the objects are collected in).
        objects[0].wall = objects[0].infill = variant == 1 ? 1 : 2;
        objects[1].wall = objects[1].infill = variant == 1 ? 2 : 1;
    }
    Print print;
    Model model;
    slice_plate(print, model, shared_config(tower_type), tower_type, objects);
    REQUIRE(print.wipe_tower_mixed_layering());
    ToolOrdering today(print, (unsigned int) -1, is_type2(print), false);
    ToolOrdering grouped(print, (unsigned int) -1, is_type2(print), true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    CHECK(plan.requested);
    CHECK_FALSE(plan.refused.empty());
    CHECK(plan.shared_groups == 0);
    CHECK_FALSE(plan.applied);
    CHECK(layer_differences(today.layer_tools(), grouped.layer_tools()) == 0);
}

TEST_CASE("Shared tool pass: a printer whose second nozzle may stay at print height keeps its layers", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Decision 9: two nozzles, not a Bambu Lab printer, not a known tool changer.
    DynamicPrintConfig config = shared_config("type2");
    config.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    config.set_key_value("printer_model", new ConfigOptionString("Generic IDEX"));
    Print print;
    Model model;
    apply_plate(print, model, config, "type2", shared_pair(20.));
    print.set_status_silent();
    print.process();
    REQUIRE(print.config().nozzle_diameter.values.size() == 2);
    REQUIRE(print.wipe_tower_mixed_layering());
    ToolOrdering today(print, (unsigned int) -1, false, false);
    ToolOrdering grouped(print, (unsigned int) -1, false, true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    CHECK(plan.requested);
    CHECK(plan.refused.find("second nozzle") != std::string::npos);
    CHECK_FALSE(plan.applied);
    CHECK(layer_differences(today.layer_tools(), grouped.layer_tools()) == 0);
}

TEST_CASE("Shared tool pass: plates of one layer height or one filament keep their layers", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 5 of the spike (single height), and owner D5 (one filament).
    const char *tower_type = GENERATE("type1", "type2");
    const int   variant    = GENERATE(0, 1);
    CAPTURE(tower_type, variant);
    std::vector<PlateObject> objects = variant == 0 ? shared_pair(20., 0.20, 0.20) : shared_pair(20.);
    if (variant == 1)
        for (PlateObject &object : objects)
            object.wall = object.infill = 1;
    Print print;
    Model model;
    DynamicPrintConfig config = shared_config(tower_type);
    apply_plate(print, model, config, tower_type, objects);
    print.set_status_silent();
    print.process();
    ToolOrdering today(print, (unsigned int) -1, is_type2(print), false);
    ToolOrdering grouped(print, (unsigned int) -1, is_type2(print), true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    CHECK(plan.requested);
    INFO("refused: " << plan.refused);
    CHECK_FALSE(plan.refused.empty());
    CHECK_FALSE(plan.applied);
    CHECK(layer_differences(today.layer_tools(), grouped.layer_tools()) == 0);
    // The same with the key off.
    Print off;
    Model off_model;
    apply_plate(off, off_model, shared_config(tower_type, false), tower_type, objects);
    off.set_status_silent();
    off.process();
    ToolOrdering off_ordering(off, (unsigned int) -1, is_type2(off), true);
    CHECK_FALSE(off_ordering.shared_pass().requested);
    CHECK(layer_differences(today.layer_tools(), off_ordering.layer_tools()) == 0);
}

TEST_CASE("Shared tool pass: a pause at a member's Z keeps that Z alone", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 6 of the spike, changed by the S2 review (g): the coarse layer at 0.40 would print in the pass anchored at the
    // fine 0.32, and the pause before the group would come one fine layer early. A Z with a custom G-code stays alone,
    // so the pause runs before 0.40 with 0.32 printed, as with the key off.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print;
    Model model;
    const DynamicPrintConfig config = shared_config(tower_type);
    apply_plate(print, model, config, tower_type, shared_pair(20.));
    model.plates_custom_gcodes[model.curr_plate_index].gcodes.push_back(CustomGCode::Item{0.40, CustomGCode::PausePrint, 1, "", ""});
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    ToolOrdering today(print, (unsigned int) -1, is_type2(print), false);
    ToolOrdering grouped(print, (unsigned int) -1, is_type2(print), true);
    REQUIRE(grouped.shared_pass().applied);
    today.assign_custom_gcodes(print);
    grouped.assign_custom_gcodes(print);
    auto paused = [](ToolOrdering &ordering) {
        std::vector<const LayerTools *> out;
        for (const LayerTools &lt : ordering.layer_tools())
            if (lt.custom_gcode != nullptr)
                out.push_back(&lt);
        return out;
    };
    const auto today_paused = paused(today);
    REQUIRE(today_paused.size() == 1);
    CHECK_THAT(today_paused.front()->print_z, WithinAbs(0.40, 1e-6));
    const auto grouped_paused = paused(grouped);
    REQUIRE(grouped_paused.size() == 1);
    CHECK_THAT(grouped_paused.front()->print_z, WithinAbs(0.40, 1e-6));
    CHECK_FALSE(grouped_paused.front()->shared_pass());
    // The fine layer below it is not in a group that reaches 0.40.
    size_t reaching = 0;
    for (const LayerTools &lt : grouped.layer_tools())
        reaching += lt.print_z < 0.40 - 1e-6 && lt.top_z() > 0.40 - 1e-6;
    CHECK(reaching == 0);
}

TEST_CASE("Shared tool pass: over variable layer heights a group spans less than the local height", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Decision 13: the function takes the local height at the anchor.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    std::vector<PlateObject> objects{profiled(0.20, ProfileA), profiled(0.20, ProfileB)};
    objects[0].placed = objects[1].placed = true;
    objects[0].at = Vec2d(-20., 0.);
    objects[1].at = Vec2d(20., 0.);
    Print print;
    Model model;
    slice_plate(print, model, shared_config(tower_type), tower_type, objects);
    REQUIRE(print.wipe_tower_mixed_layering_local());
    const MixedLayeringLocalHeight local = sliced_local_heights(print);
    ToolOrdering grouped(print, (unsigned int) -1, is_type2(print), true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    INFO("refused: " << plan.refused);
    CHECK(plan.shared_groups > 0);
    size_t broken = 0;
    for (const std::vector<coordf_t> &group : plan.members)
        broken += ! (group.back() - group.front() + EPSILON < local.at(group.front()));
    CHECK(broken == 0);
    // The same plan again: deterministic.
    ToolOrdering again(print, (unsigned int) -1, is_type2(print), true);
    CHECK(again.shared_pass().members == plan.members);
    CHECK(layer_differences(again.layer_tools(), grouped.layer_tools()) == 0);
}

TEST_CASE("Shared tool pass: groups and tool changes on the X1C, U1 and Voron plates", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // The gate's printers (6 mm cubes, 30 mm apart, walls filament 1, infill 2), against the same plate with every object
    // at the finest height: the grouped ordering should make about as many tool changes (ladder design 4, candidate C).
    const int machine = GENERATE(0, 1, 2);
    static const MixedMachine *machines[] = {&MixedX1C, &MixedU1, &MixedVoron};
    const MixedMachine        &m          = *machines[machine];
    CAPTURE(m.printer);
    auto slice = [&m](Print &print, Model &model, const std::vector<double> &layer_heights) {
        PresetBundle &b = mixed_layer_bundle(m.vendor);
        REQUIRE(b.printers.select_preset_by_name(m.printer, true));
        REQUIRE(b.prints.select_preset_by_name(m.process, true));
        REQUIRE(b.filaments.select_preset_by_name(m.filaments.front(), true));
        b.filament_presets = {m.filaments.front()};
        b.set_num_filaments(unsigned(m.filaments.size()), std::vector<std::string>{"#E01919", "#1943E0"});
        b.filament_presets = std::vector<std::string>(m.filaments.begin(), m.filaments.end());
        DynamicPrintConfig cfg = b.full_config_secure();
        cfg.set_deserialize_strict({
            {"enable_prime_tower", "1"},
            {"prime_tower_per_object", "0"},
            {"wipe_tower_x", m.tower.x()},
            {"wipe_tower_y", m.tower.y()},
            {"wipe_tower_rotation_angle", 0},
            {"print_sequence", "by layer"},
            {"mixed_layering_shared_pass", "1"},
        });
        if (std::string(m.vendor) == "Snapmaker")
            cfg.set_deserialize_strict({{"wipe_tower_material_blocks", "1"}});
        for (size_t i = 0; i < layer_heights.size(); ++i) {
            TriangleMesh cube = mesh(TestMesh::cube_20x20x20);
            cube.scale(Vec3f(1.f, 1.f, 0.3f));
            ModelObject *object = model.add_object();
            object->name        = "cube" + std::to_string(i);
            object->add_volume(cube);
            object->volumes.front()->name = object->name;
            object->config.set("wall_filament", 1);
            object->config.set("sparse_infill_filament", 2);
            object->config.set("solid_infill_filament", 2);
            object->config.set("layer_height", layer_heights[i]);
            ModelInstance *instance = object->add_instance();
            instance->set_offset(Vec3d(m.bed_center.x() + 30. * (double(i) - 0.5 * double(layer_heights.size() - 1)), m.bed_center.y(), 0.));
            object->center_around_origin();
            object->ensure_on_bed();
        }
        print.is_BBL_printer() = m.bbl;
        print.apply(model, cfg);
        print.set_status_silent();
        print.process();
    };
    Print print;
    Model model;
    slice(print, model, m.layer_heights);
    REQUIRE(print.wipe_tower_mixed_layering());
    const MixedLayeringSharedPlan &planned = print.wipe_tower_data().tool_ordering.shared_pass();
    CHECK(planned.requested);
    // S2: the plate prints the groups.
    CHECK(planned.applied);
    ToolOrdering             grouped(print, (unsigned int) -1, is_type2(print), true);
    const MixedLayeringSharedPlan &plan = grouped.shared_pass();
    // The all-finest plate.
    Print reference;
    Model reference_model;
    slice(reference, reference_model, std::vector<double>(m.layer_heights.size(), m.layer_heights.front()));
    const size_t reference_changes = tool_changes_of(reference.wipe_tower_data().tool_ordering.layer_tools());
    WARN(m.printer << ": " << plan.layers << " printed layers -> " << plan.groups << " groups, " << plan.shared_groups
                   << " of more than one layer (" << plan.shared_layers << " layers, widest " << plan.widest << " mm); tool changes "
                   << plan.without << " -> " << plan.with << " (model " << plan.model.without << " -> " << plan.model.with
                   << "); all-finest plate " << reference_changes << "; " << (plan.refused.empty() ? "applied" : plan.refused));
    REQUIRE(plan.applied);
    CHECK(planned.members == plan.members);
    CHECK(plan.with < plan.without);
    CHECK(plan.with <= reference_changes + 2);
    CHECK(plan.widest < m.layer_heights.front());
}

// Shared tool pass S2 (tests/spike_shared_tool_pass.md section 4, tests 7-12): the G-code prints the groups.
namespace {

// The S2 plates: the shared tool pass on, object labels (comments and exclude-object blocks) on.
DynamicPrintConfig shared_gcode_config(const char *tower_type, bool on = true)
{
    DynamicPrintConfig config = shared_config(tower_type, on);
    config.set_deserialize_strict({{"gcode_label_objects", "1"}, {"exclude_object", "1"}});
    return config;
}

// Three 20 mm cubes in a row, `gap` mm apart: the outer two at `fine`, the middle one at `coarse` (the
// mlh_x1c_3obj_between fixture).
std::vector<PlateObject> shared_three(double gap, double fine = 0.12, double coarse = 0.20)
{
    PlateObject a{6., fine}, b{6., coarse}, c{6., fine};
    a.placed = b.placed = c.placed = true;
    a.at = Vec2d(-20. - gap, 0.);
    b.at = Vec2d(0., 0.);
    c.at = Vec2d(20. + gap, 0.);
    return {a, b, c};
}

// Two objects side by side along X, `gap` mm apart between their boxes, centred on y 0.
std::vector<PlateObject> pair_apart(PlateObject a, PlateObject b, double gap)
{
    const double wa = plate_mesh(a).bounding_box().size().x(), wb = plate_mesh(b).bounding_box().size().x();
    a.placed = b.placed = true;
    a.at = Vec2d(-0.5 * gap - 0.5 * wa, 0.);
    b.at = Vec2d(0.5 * gap + 0.5 * wb, 0.);
    return {a, b};
}

// S2 review (d): the plates of tests 8, 9 and 11, each with the settings it varies.
struct SharedVariant
{
    const char                                      *name;
    std::vector<PlateObject>                         objects;
    std::vector<std::pair<std::string, std::string>> settings;
};

// The S2 plate config (shared_gcode_config()) with a variant's settings.
DynamicPrintConfig variant_config(const char *tower_type, const SharedVariant &variant)
{
    DynamicPrintConfig config = shared_gcode_config(tower_type);
    for (const auto &[key, value] : variant.settings)
        config.set_deserialize_strict(key, value);
    return config;
}

std::vector<SharedVariant> shared_variants()
{
    PlateObject fine{6., 0.12}, coarse{6., 0.20};
    // Worst filament assignment: the fine object all in filament 2, beside the coarse object's wall in 1.
    PlateObject fine2 = fine;
    fine2.wall = fine2.infill = 2;
    PlateObject coarse12 = coarse;
    coarse12.wall = 1;
    coarse12.infill = 2;
    PlateObject fine_cylinder = fine, coarse_cylinder = coarse;
    fine_cylinder.cylinder_radius = coarse_cylinder.cylinder_radius = 10.;
    PlateObject concave = fine;
    concave.use_test_mesh = true;
    concave.test_mesh     = TestMesh::cube_with_concave_hole;
    PlateObject overhang = coarse;
    overhang.use_test_mesh = true;
    overhang.test_mesh     = TestMesh::overhang;
    return {
        {"three 5 mm", shared_three(5.), {}},
        {"pair 5 mm", shared_pair(5.), {}},
        {"pair 2.5 mm", shared_pair(2.5), {}},
        {"pair 2 mm, spiral lift 1 mm", pair_apart(fine, coarse, 2.), {{"z_hop_types", "Spiral Lift"}, {"z_hop", "1"}, {"retraction_minimum_travel", "0.5"}}},
        {"pair 2 mm, slope lift", pair_apart(fine, coarse, 2.), {{"z_hop_types", "Slope Lift"}, {"z_hop", "0.4"}}},
        {"pair 2 mm, avoid crossing walls", pair_apart(fine, coarse, 2.), {{"reduce_crossing_wall", "1"}}},
        {"pair 2 mm, no z hop", pair_apart(fine, coarse, 2.), {{"z_hop", "0"}}},
        {"pair 2 mm, worst filaments", pair_apart(fine2, coarse12, 2.), {{"z_hop_types", "Spiral Lift"}, {"z_hop", "0.4"}}},
        {"cylinders 2 mm, spiral lift 1 mm", pair_apart(fine_cylinder, coarse_cylinder, 2.), {{"z_hop_types", "Spiral Lift"}, {"z_hop", "1"}}},
        {"concave beside a cube, avoid crossing walls", pair_apart(concave, coarse, 2.5), {{"reduce_crossing_wall", "1"}, {"z_hop_types", "Spiral Lift"}}},
        {"supports", pair_apart(fine, overhang, 5.), {{"enable_support", "1"}, {"support_type", "normal(auto)"}}},
    };
}

bool starts_with(const std::string_view s, const char *prefix) { return s.rfind(prefix, 0) == 0; }

// The label block a G-code line opens ("" if none): Bambu Lab ("; start printing object, unique label id: N"), Klipper
// (EXCLUDE_OBJECT_START NAME=...) or Marlin / RepRap (M486 S<n>, n >= 0).
std::string block_start(const std::string_view raw)
{
    static const char *bbl = "; start printing object, unique label id: ";
    static const char *klipper = "EXCLUDE_OBJECT_START NAME=";
    static const char *marlin = "M486 S";
    if (starts_with(raw, bbl))
        return std::string(raw.substr(strlen(bbl)));
    if (starts_with(raw, klipper))
        return std::string(raw.substr(strlen(klipper)));
    if (starts_with(raw, marlin) && raw.size() > strlen(marlin) && raw[strlen(marlin)] != '-') {
        std::string id(raw.substr(strlen(marlin)));
        return id.substr(0, id.find_first_of(" ;\r"));
    }
    return {};
}

bool block_end(const std::string_view raw)
{
    return starts_with(raw, "; stop printing object, unique label id: ") || starts_with(raw, "EXCLUDE_OBJECT_END") ||
           starts_with(raw, "M486 S-1");
}

bool motion(const GCodeReader::GCodeLine &line)
{
    return line.cmd_is("G0") || line.cmd_is("G1") || line.cmd_is("G2") || line.cmd_is("G3");
}

// The XY points a move passes through: its ends, and for a G2 / G3 points along the arc every 0.2 mm (a full circle,
// start = end, is not its zero-length chord).
std::vector<Vec2d> move_points(const GCodeReader &self, const GCodeReader::GCodeLine &line)
{
    const Vec2d a(self.x(), self.y()), b(line.new_X(self), line.new_Y(self));
    float i = 0.f, j = 0.f;
    const bool arc = (line.cmd_is("G2") || line.cmd_is("G3")) && (line.has_value('I', i) | line.has_value('J', j));
    if (! arc)
        return {a, b};
    const Vec2d  c  = a + Vec2d(i, j);
    const double r  = (a - c).norm();
    const double a0 = std::atan2(a.y() - c.y(), a.x() - c.x());
    double       a1 = std::atan2(b.y() - c.y(), b.x() - c.x());
    if (line.cmd_is("G2"))
        while (a1 >= a0) a1 -= 2. * PI;
    else
        while (a1 <= a0) a1 += 2. * PI;
    const int          n = std::max(2, int(std::abs(a1 - a0) * std::max(r, 0.1) / 0.2) + 1);
    std::vector<Vec2d> out;
    for (int k = 0; k <= n; ++k) {
        const double t = a0 + (a1 - a0) * double(k) / n;
        out.emplace_back(c + r * Vec2d(std::cos(t), std::sin(t)));
    }
    out.back() = b;
    return out;
}

bool layer_change_line(const std::string_view raw) { return raw == "; CHANGE_LAYER" || raw == ";LAYER_CHANGE"; }

// The Z a layer reports (";Z:" / "; Z_HEIGHT:"), or -1.
double reported_layer_z(const std::string_view raw)
{
    if (starts_with(raw, ";Z:"))
        return std::atof(std::string(raw.substr(3)).c_str());
    if (starts_with(raw, "; Z_HEIGHT:"))
        return std::atof(std::string(raw.substr(11)).c_str());
    return -1.;
}

struct LowTravelScan
{
    size_t objects    = 0;
    // Moves below another object's printed top that pass within `near_mm` of its box: the ones the scan had to look at.
    size_t checked    = 0;
    size_t violations = 0;
    std::string first;
    std::map<std::string, BoundingBoxf> boxes;
};

// The low travel scan of scripts/gcode_low_travel_scan.py (spike section 4, test 9), on boxes: no move below the top an
// object has been printed to within `margin` of the box of its extrusions (one box per label block id). A move counts at
// its lower Z; a Z-only move is a point; G2 / G3 are sampled along the arc. `checked` counts the moves below such a top
// within `near_mm` of the box, so a pass with checked > 0 shows the scan looked at moves beside a taller neighbour.
LowTravelScan low_travel_scan(const std::string &gcode, double margin = 1.5, double near_mm = 6.)
{
    struct Move { std::vector<Vec2d> points; double z; bool extrudes; std::string block; };
    std::vector<Move> moves;
    std::string       block;
    GCodeReader       parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (std::string start = block_start(raw); ! start.empty()) {
            block = start;
            return;
        }
        if (block_end(raw)) {
            block.clear();
            return;
        }
        if (! motion(line) || ! (line.has_x() || line.has_y() || line.has_z()))
            return;
        moves.push_back({move_points(self, line), std::min<double>(self.z(), line.new_Z(self)), line.extruding(self), block});
    });
    LowTravelScan out;
    for (const Move &m : moves)
        if (m.extrudes && ! m.block.empty())
            for (const Vec2d &p : m.points)
                out.boxes[m.block].merge(p);
    out.objects = out.boxes.size();
    auto distance = [](const BoundingBoxf &box, const Vec2d &p) {
        const double dx = std::max({box.min.x() - p.x(), 0., p.x() - box.max.x()});
        const double dy = std::max({box.min.y() - p.y(), 0., p.y() - box.max.y()});
        return std::hypot(dx, dy);
    };
    std::map<std::string, double> top;
    for (const Move &m : moves) {
        for (const auto &[id, box] : out.boxes) {
            auto it = top.find(id);
            if (it == top.end() || it->second <= m.z + 0.002)
                continue;
            // Sample each segment every 0.1 mm against the box.
            double closest = std::numeric_limits<double>::max();
            for (size_t s = 0; s + 1 < m.points.size(); ++s) {
                const Vec2d &a = m.points[s], &b = m.points[s + 1];
                const int    n = std::max(1, int((b - a).norm() / 0.1));
                for (int k = 0; k <= n; ++k)
                    closest = std::min(closest, distance(box, a + (b - a) * (double(k) / n)));
            }
            if (closest > near_mm)
                continue;
            ++out.checked;
            if (closest <= margin && out.violations++ == 0)
                out.first = (m.extrudes ? "extrusion" : "move") + std::string(" at Z ") + std::to_string(m.z) + " " + std::to_string(closest) +
                            " mm from object " + id + " printed to Z " + std::to_string(it->second) + " (move in block '" + m.block + "')";
        }
        if (m.extrudes && ! m.block.empty())
            top[m.block] = std::max(top[m.block], m.z);
    }
    return out;
}

// The G-code with three moves appended that the scan must fail on, each beside or over the first object's box after
// everything is printed, at Z 0.3: a straight travel across it, a Z-only descent over it, and a full circle from 3 mm
// outside its right edge reaching 1 mm into it (its chord is a point). Which kinds: 1 travel, 2 descent, 4 arc.
std::string doctored(const std::string &gcode, const BoundingBoxf &box, int kinds)
{
    std::ostringstream extra;
    const Vec2d        c = box.center();
    extra << "G1 Z5 F600\n";
    if (kinds & 1)
        extra << "G1 X" << box.min.x() - 3. << " Y" << c.y() << " F3000\nG1 Z0.3 F600\nG1 X" << box.max.x() + 3. << " Y" << c.y() << " F3000\nG1 Z5 F600\n";
    if (kinds & 2)
        extra << "G1 X" << c.x() << " Y" << c.y() << " F3000\nG1 Z0.3 F600\nG1 Z5 F600\n";
    if (kinds & 4)
        extra << "G1 X" << box.max.x() + 3. << " Y" << c.y() << " F3000\nG1 Z0.3 F600\nG2 X" << box.max.x() + 3. << " Y" << c.y()
              << " I-2 J0 F3000\nG1 Z5 F600\n";
    return gcode + extra.str();
}

// Object extrusions at a Z that is not one of their own object's layers (tower extrusions apart), by the comment labels
// ("; printing object <name> id:<id> copy <n>").
size_t object_extrusions_off_own_layers(const Print &print, const std::string &gcode)
{
    std::map<std::string, std::vector<double>> zs;
    for (const PrintObject *object : print.objects()) {
        for (const Layer *layer : object->layers())
            zs[std::to_string(object->get_id())].push_back(layer->print_z);
        // Its supports print on their own layers.
        for (const SupportLayer *layer : object->support_layers())
            zs[std::to_string(object->get_id())].push_back(layer->print_z);
    }
    size_t      off = 0;
    std::string object;
    bool        tower = false;
    GCodeReader parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (starts_with(raw, "; printing object ")) {
            const size_t id = raw.rfind(" id:"), copy = raw.rfind(" copy ");
            object = std::string(raw.substr(id + 4, copy - id - 4));
        } else if (starts_with(raw, "; stop printing object "))
            object.clear();
        else if (starts_with(raw, ";TYPE:") || starts_with(raw, "; FEATURE: "))
            tower = raw.find("Prime tower") != std::string_view::npos;
        else if (! object.empty() && ! tower && line.extruding(self) && (line.has_x() || line.has_y())) {
            const std::vector<double> &own = zs[object];
            const double               z   = self.z();
            if (std::none_of(own.begin(), own.end(), [z](double lz) { return std::abs(lz - z) < 0.002; })) {
                UNSCOPED_INFO("object " << object << " extrudes at Z " << z);
                ++off;
            }
        }
    });
    return off;
}

struct SharedLayers
{
    size_t              changes = 0;
    std::vector<double> zs;
};

SharedLayers shared_layer_changes(const std::string &gcode)
{
    SharedLayers   out;
    std::istringstream in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (! line.empty() && line.back() == '\r')
            line.pop_back();
        if (layer_change_line(line))
            ++out.changes;
        else if (const double z = reported_layer_z(line); z >= 0.)
            out.zs.push_back(z);
    }
    return out;
}

// Test 11: in a grouped layer, each visit is one label block that holds its own Z moves. Before its first extrusion the
// block goes (1) up: a Z-only move to at least the reported layer Z, before any XY move; (2) level: every XY move at
// that Z; (3) down: a Z-only move to the Z it then prints at. After the block, the first move is a Z-only one up to at
// least the reported Z, or the next block starts. Inside such a block no G2 / G3 changes Z (S2 review (b): no spiral
// lift). `visits` counts the blocks whose extrusions are below the layer's reported Z (the members under the top).
struct VisitCheck
{
    size_t visits      = 0;
    size_t no_up       = 0; // the first move is not a Z-only one up to the layer Z
    size_t not_level   = 0; // an XY move before the first extrusion off the up Z
    size_t no_down     = 0; // the last move before the first extrusion is not a Z-only one to the printing Z
    size_t no_lift     = 0; // after the block, a move other than the lift (or the next block)
    size_t spiral_arcs = 0; // G2 / G3 moves with a Z change in the block
    std::string first;
};

VisitCheck check_visits(const std::string &gcode)
{
    VisitCheck  out;
    double      layer_z = -1.;
    enum class State { Outside, Start, Up, Down, Printing } state = State::Outside;
    double      up_z = 0., down_z = -1.;
    bool        below = false, after = false, extruded = false;
    size_t      line_no = 0;
    std::string pending; // the faults of the open block, counted once its "below" is known
    int         faults[4] = {0, 0, 0, 0};
    size_t      arcs = 0;
    GCodeReader parser;
    auto note = [&](int fault, const std::string &what) {
        if (faults[fault]++ == 0 && pending.empty())
            pending = "line " + std::to_string(line_no) + ": " + what;
    };
    auto close = [&]() {
        if (state != State::Outside && below) {
            ++out.visits;
            out.no_up += faults[0] > 0;
            out.not_level += faults[1] > 0;
            out.no_down += faults[2] > 0;
            out.spiral_arcs += arcs;
            if (out.first.empty() && (faults[0] || faults[1] || faults[2] || arcs))
                out.first = pending.empty() ? "line " + std::to_string(line_no) + ": spiral arc" : pending;
            after = true;
        }
        state = State::Outside;
        below = extruded = false;
        up_z = 0.;
        down_z = -1.;
        pending.clear();
        std::fill(std::begin(faults), std::end(faults), 0);
        arcs = 0;
    };
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        ++line_no;
        const std::string_view raw = line.raw();
        if (const double z = reported_layer_z(raw); z >= 0.) {
            layer_z = z;
            return;
        }
        if (! block_start(raw).empty()) {
            close();
            after = false;
            state = State::Start;
            return;
        }
        if (block_end(raw)) {
            close();
            return;
        }
        if (! motion(line))
            return;
        const bool xy = line.has_x() || line.has_y(), z_only = line.has_z() && ! xy;
        if (! xy && ! line.has_z())
            return; // E only
        if (state == State::Outside) {
            // After a visit below the top: the lift first.
            if (after) {
                if (! (z_only && line.new_Z(self) >= layer_z - 0.002)) {
                    ++out.no_lift;
                    if (out.first.empty())
                        out.first = "line " + std::to_string(line_no) + ": no lift after a visit";
                }
                after = false;
            }
            return;
        }
        if ((line.cmd_is("G2") || line.cmd_is("G3")) && line.has_z() && std::abs(line.new_Z(self) - self.z()) > 1e-4)
            ++arcs;
        if (line.extruding(self)) {
            if (! extruded) {
                extruded = true;
                if (state == State::Start)
                    note(0, "no up move first");
                if (down_z < 0. || std::abs(down_z - self.z()) > 0.002)
                    note(2, "no down move to the printing Z");
            }
            if (self.z() < layer_z - 0.002)
                below = true;
            state = State::Printing;
            return;
        }
        if (state == State::Printing)
            return;
        if (state == State::Start) {
            if (z_only && line.new_Z(self) >= layer_z - 0.002) {
                up_z  = line.new_Z(self);
                state = State::Up;
            } else
                note(0, "no up move first");
            return;
        }
        // Up (or Down: a level move after a down move is a fault too).
        if (z_only) {
            down_z = line.new_Z(self);
            state  = State::Down;
        } else if (state == State::Down || std::abs(line.new_Z(self) - up_z) > 0.002) {
            note(1, "a move off the up Z before the first extrusion");
        }
    });
    close();
    return out;
}

} // namespace

TEST_CASE("Shared tool pass S2: the G-code makes the planned tool changes, as few as the all-fine plate", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 7 of the spike.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print, off, fine;
    Model model, off_model, fine_model;
    const std::string gcode     = slice_plate(print, model, shared_gcode_config(tower_type), tower_type, shared_pair(20.));
    const std::string off_gcode = slice_plate(off, off_model, shared_gcode_config(tower_type, false), tower_type, shared_pair(20.));
    const std::string fine_gcode = slice_plate(fine, fine_model, shared_gcode_config(tower_type, false), tower_type, shared_pair(20., 0.12, 0.12));
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    CHECK_FALSE(plan.rebuilt);
    CHECK(gcode_tool_changes(gcode) == plan.with);
    CHECK(planned_tool_changes(print) == plan.with);
    CHECK(gcode_tool_changes(off_gcode) == plan.without);
    CHECK(gcode_tool_changes(gcode) < gcode_tool_changes(off_gcode));
    WARN(tower_type << ": tool changes key off " << gcode_tool_changes(off_gcode) << ", key on " << gcode_tool_changes(gcode)
                    << ", all-fine plate " << gcode_tool_changes(fine_gcode));
    CHECK(gcode_tool_changes(gcode) <= gcode_tool_changes(fine_gcode) + 2);
}

TEST_CASE("Shared tool pass S2: every extrusion at its own layer Z, the tower at its layers", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 8 of the spike; with supports (S2 review (d)).
    const char *tower_type = GENERATE("type1", "type2");
    const int   index      = GENERATE(0, 10);
    const SharedVariant variant = shared_variants()[size_t(index)];
    CAPTURE(tower_type, variant.name);
    Print print;
    Model model;
    const std::string gcode = slice_plate(print, model, variant_config(tower_type, variant), tower_type, variant.objects);
    INFO("refused: " << print.wipe_tower_data().tool_ordering.shared_pass().refused);
    REQUIRE(print.wipe_tower_data().tool_ordering.shared_pass().applied);
    if (index == 10) {
        size_t support_layers = 0;
        for (const PrintObject *object : print.objects())
            support_layers += object->support_layers().size();
        CHECK(support_layers > 0);
    }
    CHECK(object_extrusions_off_own_layers(print, gcode) == 0);
    std::vector<double> tower_zs;
    for (const LayerTools &lt : layer_tools(print))
        if (lt.has_wipe_tower)
            tower_zs.push_back(lt.wipe_tower_print_z > 0. ? lt.wipe_tower_print_z : lt.print_z);
    size_t off_tower = 0;
    for (const double z : tower_extrusion_z(gcode))
        if (std::none_of(tower_zs.begin(), tower_zs.end(), [z](double tz) { return std::abs(tz - z) < 0.002; })) {
            UNSCOPED_INFO("tower extrusion at Z " << z);
            ++off_tower;
        }
    CHECK(off_tower == 0);
}

TEST_CASE("Shared tool pass S2: no move below a printed top beside another object", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 9 of the spike, with the S2 review's (d) plates: objects 2 mm apart (the clearance) with spiral, slope and no
    // lift, avoid crossing walls, the worst filament assignment, cylinders, a concave object, supports. The scan takes
    // arcs as arcs and Z-only moves as points, at a 1.5 mm margin; it must see moves beside a taller neighbour (checked)
    // and must fail on the same G-code with a low travel, a Z-only descent or an arc added.
    const char *tower_type = GENERATE("type1", "type2");
    const int   index      = GENERATE(range(0, 11));
    const SharedVariant variant = shared_variants()[size_t(index)];
    CAPTURE(tower_type, variant.name);
    Print print;
    Model model;
    const std::string gcode = slice_plate(print, model, variant_config(tower_type, variant), tower_type, variant.objects);
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    const LowTravelScan scan = low_travel_scan(gcode);
    INFO("first: " << scan.first);
    CHECK(scan.objects == print.objects().size());
    CHECK(scan.checked > 0);
    CHECK(scan.violations == 0);
    REQUIRE_FALSE(scan.boxes.empty());
    const BoundingBoxf &box = scan.boxes.begin()->second;
    for (const int kind : {1, 2, 4}) {
        CAPTURE(kind);
        CHECK(low_travel_scan(doctored(gcode, box, kind)).violations > 0);
    }
}

TEST_CASE("Shared tool pass S2: one layer change per group, rising", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 10 of the spike; the total layer number and the progress layers too (S2 review (d)).
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print;
    Model model;
    const std::string gcode = slice_plate(print, model, shared_gcode_config(tower_type), tower_type, shared_pair(20.));
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    REQUIRE(plan.applied);
    const SharedLayers layers = shared_layer_changes(gcode);
    CHECK(layers.changes == plan.groups);
    CHECK(layers.zs.size() == plan.groups);
    CHECK(layer_tools(print).size() == plan.groups);
    size_t not_rising = 0;
    for (size_t i = 1; i < layers.zs.size(); ++i)
        not_rising += ! (layers.zs[i] > layers.zs[i - 1] + 1e-4);
    CHECK(not_rising == 0);
    // Each reported Z is its group's top.
    size_t wrong = 0;
    for (size_t i = 0; i < layers.zs.size() && i < layer_tools(print).size(); ++i)
        wrong += std::abs(layers.zs[i] - layer_tools(print)[i].top_z()) > 1e-4;
    CHECK(wrong == 0);
    // "; total layer number: N" and the last "M73 L<n>" (where the flavour writes them) count the groups.
    long total = -1, last_m73 = -1;
    std::istringstream in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (! line.empty() && line.back() == '\r')
            line.pop_back();
        if (starts_with(line, "; total layer number: "))
            total = std::atol(line.c_str() + 22);
        else if (starts_with(line, "M73 L"))
            last_m73 = std::max(last_m73, long(std::atol(line.c_str() + 5)));
    }
    CHECK(total == long(plan.groups));
    if (last_m73 >= 0)
        CHECK(last_m73 == long(plan.groups));
}

TEST_CASE("Shared tool pass S2: each visit is one label block: up, level, down, then a lift", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 11 of the spike, by label flavour (Bambu Lab, Klipper, Marlin M486), and with spiral lift (S2 review (b): a
    // visit lifts straight, no spiral arc in it).
    struct Case { const char *tower_type; const char *flavor; int variant; };
    static const Case cases[] = {{"type1", "klipper", 0}, {"type2", "klipper", 0}, {"type2", "marlin2", 0},
                                 {"type1", "klipper", 3}, {"type2", "klipper", 3}, {"type2", "marlin2", 9}};
    const Case &c = cases[GENERATE(range(0, 6))];
    const SharedVariant variant = shared_variants()[size_t(c.variant)];
    CAPTURE(c.tower_type, c.flavor, variant.name);
    DynamicPrintConfig config = variant_config(c.tower_type, variant);
    config.set_deserialize_strict("gcode_flavor", c.flavor);
    Print print;
    Model model;
    const std::string gcode = slice_plate(print, model, config, c.tower_type, variant.objects);
    REQUIRE(print.wipe_tower_data().tool_ordering.shared_pass().applied);
    if (std::string(c.flavor) == "marlin2")
        CHECK(gcode.find("M486 S-1") != std::string::npos);
    const VisitCheck v = check_visits(gcode);
    INFO("first: " << v.first);
    CHECK(v.visits > 0);
    CHECK(v.no_up == 0);
    CHECK(v.not_level == 0);
    CHECK(v.no_down == 0);
    CHECK(v.no_lift == 0);
    CHECK(v.spiral_arcs == 0);
}

TEST_CASE("Shared tool pass S2: an object near the prime tower groups with nothing", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S2 review (a): the tower prints at the anchor Z, below the group top. The coarse cube 1 mm in front of the tower's
    // front edge (brim and run-in reserve put it nearer still) groups with nothing; 25 mm away it groups.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    for (const double gap_to_tower : {1., 25.}) {
        CAPTURE(gap_to_tower);
        std::vector<PlateObject> objects = shared_pair(10.);
        // The coarse one under the tower's middle (x 15 + 35 / 2), its back edge gap_to_tower before the tower's front.
        objects[1].at = Vec2d(32.5, SharedTowerY - gap_to_tower - 10.);
        objects[0].at = Vec2d(objects[1].at.x() - 30., objects[1].at.y());
        Print print;
        Model model;
        slice_plate(print, model, shared_gcode_config(tower_type), tower_type, objects);
        const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
        INFO("refused: " << plan.refused);
        if (gap_to_tower < 2.) {
            CHECK(plan.near_tower >= 1);
            CHECK_FALSE(plan.applied);
            CHECK(plan.refused.find("prime tower") != std::string::npos);
        } else {
            CHECK(plan.near_tower == 0);
            CHECK(plan.applied);
        }
    }
}

namespace {

// The G-code lines that differ between two slices, but for the key's own line (see without_shared_key()).
size_t gcode_differences(const std::string &a, const std::string &b, std::string &first)
{
    const std::string  a_text = without_shared_key(a), b_text = without_shared_key(b);
    std::istringstream a_lines(a_text), b_lines(b_text);
    std::string        a_line, b_line;
    size_t             line_no = 0, differ = 0;
    while (std::getline(a_lines, a_line) && std::getline(b_lines, b_line)) {
        ++line_no;
        if (a_line != b_line && differ++ == 0)
            first = std::to_string(line_no) + ": [" + a_line + "] vs [" + b_line + "]";
    }
    return differ + (a_text.size() != b_text.size() ? 1 : 0);
}

} // namespace

TEST_CASE("Shared tool pass S2: a plate the grouping saves no tool change on prints as with the key off", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Owner D5 on a slice, and test 12 of the spike where the key is on but nothing groups. A plate that groups prints
    // fewer tool changes; a refused one (too close, the last row; or saving nothing, by the model or the built ordering)
    // prints the key-off G-code but for the key's own line. Slicing found no two-object plate the grouping saves nothing
    // on (any coarse layer between two fine ones may follow the other filament); the count itself is tested in "the tool
    // change count decides", and a plate it refuses takes the same path as the clearance refusal here.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    // (fine wall, fine infill, coarse wall, coarse infill, gap)
    static const int filaments[][5] = {{2, 1, 2, 2, 20}, {1, 1, 1, 2, 20}, {2, 1, 1, 1, 20}, {1, 2, 2, 2, 20}, {2, 1, 2, 1, 1}};
    size_t           refused        = 0;
    for (const auto &f : filaments) {
        std::vector<PlateObject> objects = shared_pair(double(f[4]));
        objects[0].wall = f[0]; objects[0].infill = f[1];
        objects[1].wall = f[2]; objects[1].infill = f[3];
        Print on, off;
        Model on_model, off_model;
        const std::string on_gcode  = slice_plate(on, on_model, shared_gcode_config(tower_type, true), tower_type, objects);
        const MixedLayeringSharedPlan &plan = on.wipe_tower_data().tool_ordering.shared_pass();
        WARN(tower_type << " fine " << f[0] << "/" << f[1] << ", coarse " << f[2] << "/" << f[3] << ": "
                        << (plan.applied ? "applied" : plan.refused) << ", model " << plan.model.without << " -> " << plan.model.with
                        << ", built " << plan.without << " -> " << plan.with);
        CHECK(plan.requested);
        if (plan.applied) {
            CHECK(plan.with < plan.without);
            continue;
        }
        ++refused;
        const std::string off_gcode = slice_plate(off, off_model, shared_gcode_config(tower_type, false), tower_type, objects);
        CHECK(layer_differences(off.wipe_tower_data().tool_ordering.layer_tools(), on.wipe_tower_data().tool_ordering.layer_tools()) == 0);
        std::string  first;
        const size_t differ = gcode_differences(on_gcode, off_gcode, first);
        INFO("first difference at line " << first);
        CHECK(differ == 0);
    }
    CHECK(refused > 0);
}

TEST_CASE("Shared tool pass S2: a grouped build discarded on the H2D rebuilds today's ordering", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S2 review (e): on a grouping machine the grouped build writes the nozzle grouping to the Print. When the grouped
    // ordering is then discarded (forced here; naturally when the built ordering saves nothing), today's ordering is
    // built again: the plan says rebuilt, and the G-code is the key-off G-code but for the key's own line and the labels.
    const MixedMachine &m = MixedH2D;
    auto apply = [&m](Print &print, Model &model, bool on) {
        PresetBundle &b = mixed_layer_bundle(m.vendor);
        REQUIRE(b.printers.select_preset_by_name(m.printer, true));
        REQUIRE(b.prints.select_preset_by_name(m.process, true));
        REQUIRE(b.filaments.select_preset_by_name(m.filaments.front(), true));
        b.filament_presets = {m.filaments.front()};
        b.set_num_filaments(unsigned(m.filaments.size()), std::vector<std::string>{"#E01919", "#1943E0"});
        b.filament_presets = std::vector<std::string>(m.filaments.begin(), m.filaments.end());
        DynamicPrintConfig cfg = b.full_config_secure();
        cfg.set_deserialize_strict({
            {"enable_prime_tower", "1"},
            {"prime_tower_per_object", "0"},
            {"wipe_tower_x", m.tower.x()},
            {"wipe_tower_y", m.tower.y()},
            {"wipe_tower_rotation_angle", 0},
            {"print_sequence", "by layer"},
            {"mixed_layering_shared_pass", on ? "1" : "0"},
        });
        for (size_t i = 0; i < m.layer_heights.size(); ++i) {
            TriangleMesh cube = mesh(TestMesh::cube_20x20x20);
            cube.scale(Vec3f(1.f, 1.f, 0.3f));
            ModelObject *object = model.add_object();
            object->name        = "cube" + std::to_string(i);
            object->add_volume(cube);
            object->volumes.front()->name = object->name;
            object->config.set("wall_filament", 1);
            object->config.set("sparse_infill_filament", 2);
            object->config.set("solid_infill_filament", 2);
            object->config.set("layer_height", m.layer_heights[i]);
            ModelInstance *instance = object->add_instance();
            instance->set_offset(Vec3d(m.bed_center.x() + 30. * (double(i) - 0.5 * double(m.layer_heights.size() - 1)), m.bed_center.y(), 0.));
            object->center_around_origin();
            object->ensure_on_bed();
        }
        print.is_BBL_printer() = m.bbl;
        print.apply(model, cfg);
    };
    // Lines that name model ids, which differ between two models of the same plate.
    auto without_ids = [](const std::string &gcode) {
        std::istringstream in(gcode);
        std::string        out;
        for (std::string line; std::getline(in, line);)
            if (line.rfind("M624 ", 0) != 0 && line.find(" id:") == std::string::npos)
                out += line + "\n";
        return out;
    };
    Print on, off;
    Model on_model, off_model;
    apply(on, on_model, true);
    std::string on_gcode;
    {
        const ToolOrdering::SharedPassDiscardForTests discard;
        REQUIRE_NOTHROW(on_gcode = gcode(on));
    }
    const MixedLayeringSharedPlan &plan = on.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.built);
    CHECK_FALSE(plan.applied);
    CHECK(plan.rebuilt);
    apply(off, off_model, false);
    std::string off_gcode;
    REQUIRE_NOTHROW(off_gcode = gcode(off));
    CHECK(layer_differences(off.wipe_tower_data().tool_ordering.layer_tools(), on.wipe_tower_data().tool_ordering.layer_tools()) == 0);
    CHECK(on.config().filament_map.values == off.config().filament_map.values);
    std::string  first;
    const size_t differ = gcode_differences(without_ids(on_gcode), without_ids(off_gcode), first);
    INFO("first difference at line " << first);
    CHECK(differ == 0);
}

// ---------------------------------------------------------------------------------------------------------------------
// Shared tool pass S3: on by default, the estimate and the note follow the groups, plates without a prime tower group too
// (owner D5), and the groups are planned again when an object or the tower moves.

TEST_CASE("Shared tool pass S3: the key is on by default and shown outside Developer mode", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    const ConfigOptionDef *def = print_config_def.get("mixed_layering_shared_pass");
    REQUIRE(def != nullptr);
    CHECK(def->mode == comAdvanced);
    CHECK(def->default_value->getBool());
    CHECK(DynamicPrintConfig::full_print_config().opt_bool("mixed_layering_shared_pass"));
}

TEST_CASE("Shared tool pass S3: the pre-slice box follows the groups and is not smaller than the tower made", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 13 of the spike on the test printer.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    const DynamicPrintConfig config = shared_config(tower_type);
    // The replay: the groups hold the plate's tool changes in fewer tower layers.
    const std::vector<MixedLayeringObject> objects{replay_object(0.12, 6.), replay_object(0.20, 6.)};
    CHECK(mixed_layering_purge_factor(config, objects, true) < mixed_layering_purge_factor(config, objects));
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, shared_pair(20.));
    EstimatedAndMade r;
    r.estimate                        = print.estimate_plate_wipe_tower_footprint();
    const WipeTowerFootprint unshared = print.estimate_plate_wipe_tower_footprint(false);
    CHECK(r.estimate.depth <= unshared.depth);
    // What validate() and the placement use before slicing.
    CHECK(double(print.wipe_tower_data(2).depth) == double(float(r.estimate.depth)));
    REQUIRE_NOTHROW(gcode(print));
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    r.made_width = print.wipe_tower_data().width;
    r.made_depth = print.wipe_tower_data().depth;
    check_estimate_bounds_made(r);
}

TEST_CASE("Shared tool pass S3: the pre-slice box is not smaller than the tower made, filament by filament", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // The estimate decides on each object's filaments over all its layers, the slice on each layer's: the S2 rows of
    // "a plate the grouping saves no tool change on" (the last too close to share) with the key on.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    // (fine wall, fine infill, coarse wall, coarse infill, gap)
    static const int filaments[][5] = {{2, 1, 2, 2, 20}, {1, 1, 1, 2, 20}, {2, 1, 1, 1, 20}, {1, 2, 2, 2, 20}, {2, 1, 2, 1, 1}};
    for (const auto &f : filaments) {
        CAPTURE(f[0], f[1], f[2], f[3], f[4]);
        std::vector<PlateObject> objects = shared_pair(double(f[4]));
        objects[0].wall = f[0]; objects[0].infill = f[1];
        objects[1].wall = f[2]; objects[1].infill = f[3];
        Print print;
        Model model;
        apply_plate(print, model, shared_config(tower_type), tower_type, objects);
        EstimatedAndMade r;
        r.estimate = print.estimate_plate_wipe_tower_footprint();
        REQUIRE_NOTHROW(gcode(print));
        r.made_width = print.wipe_tower_data().width;
        r.made_depth = print.wipe_tower_data().depth;
        INFO("estimated " << r.estimate.width << " x " << r.estimate.depth << ", made " << r.made_width << " x " << r.made_depth
                          << (print.wipe_tower_data().tool_ordering.shared_pass().applied ? ", grouped" : ", not grouped"));
        CHECK(r.estimate.depth >= r.made_depth - 1e-3);
        CHECK(r.estimate.width >= r.made_width - 1e-3);
    }
}

TEST_CASE("Shared tool pass S3: the pre-slice box keeps PR 3's size where the slice may not group", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Decision 13 of the spike: supports, objects too close to each other or to the tower, a tall skirt, the key off.
    const char *tower_type = GENERATE("type1", "type2");
    const int   variant    = GENERATE(0, 1, 2, 3, 4);
    CAPTURE(tower_type, variant);
    DynamicPrintConfig       config  = shared_config(tower_type, variant != 4);
    std::vector<PlateObject> objects = shared_pair(variant == 1 ? 1. : 20.);
    if (variant == 0)
        config.set_deserialize_strict({{"enable_support", "1"}});
    if (variant == 2) {
        // The coarse cube 1 mm in front of the tower (the S2 near-tower plate).
        objects[1].at = Vec2d(32.5, SharedTowerY - 1. - 10.);
        objects[0].at = Vec2d(objects[1].at.x() - 30., objects[1].at.y());
    }
    if (variant == 3)
        config.set_deserialize_strict({{"skirt_loops", "1"}, {"skirt_height", "3"}});
    Print print;
    Model model;
    apply_plate(print, model, config, tower_type, objects);
    const WipeTowerFootprint estimate = print.estimate_plate_wipe_tower_footprint();
    const WipeTowerFootprint unshared = print.estimate_plate_wipe_tower_footprint(false);
    CHECK(estimate.depth == unshared.depth);
    CHECK(estimate.width == unshared.width);
}

TEST_CASE("Shared tool pass S3: flush into infill reaches a member that is not the anchor", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 14 of the spike: a grouped layer holds each object once, at one of its member Zs; the flush into infill finds
    // the infill of the objects whose layer is above the anchor too. The tower's purge never drops below the minimum.
    DynamicPrintConfig config = shared_config("type2");
    config.set_deserialize_strict({{"purge_in_prime_tower", "1"}, {"flush_into_infill", "1"}, {"flush_multiplier", "1"}});
    Print print;
    Model model;
    slice_plate(print, model, config, "type2", shared_pair(20.));
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    size_t members_marked = 0, member_layers = 0;
    for (const LayerTools &lt : layer_tools(print)) {
        if (! lt.shared_pass())
            continue;
        for (const PrintObject *object : print.objects()) {
            if (object->get_layer_at_printz(lt.print_z, EPSILON) != nullptr)
                continue; // the anchor's object
            ++member_layers;
            members_marked += const_cast<LayerTools &>(lt).wiping_extrusions().overridden_entities(object);
        }
    }
    CHECK(member_layers > 0);
    CHECK(members_marked > 0);
    const std::vector<double> &minimum = print.config().filament_minimal_purge_on_wipe_tower.values;
    size_t                     changes = 0, below = 0;
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (tcr.initial_tool >= 0 && tcr.new_tool >= 0 && tcr.initial_tool != tcr.new_tool) {
                ++changes;
                below += double(tcr.purge_volume) < minimum[size_t(tcr.new_tool) % minimum.size()] - 1e-3;
            }
    CHECK(changes > 0);
    CHECK(below == 0);
}

TEST_CASE("Shared tool pass S3: three filaments, two shared: the tool changes the model counts", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 15 of the spike: objects on filaments 1 + 2 and 2 + 3.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = mixed_tower_config(tower_type, 3);
    config.set_key_value("mixed_layering_shared_pass", new ConfigOptionBool(true));
    config.option<ConfigOptionFloats>("wipe_tower_y")->values = {SharedTowerY};
    std::vector<PlateObject> objects = shared_pair(20.);
    objects[0].wall = 1;
    objects[0].infill = 2;
    objects[1].wall = 2;
    objects[1].infill = 3;
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, config, tower_type, objects);
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    // The model decides; the built counts are what the G-code makes.
    INFO(tower_type << ": model " << plan.model.without << " -> " << plan.model.with << ", built " << plan.without << " -> " << plan.with);
    CHECK(plan.model.saves());
    // S3 review (d): the estimate replays the model, so the model must never count fewer grouped changes than the build
    // makes (the box would then be too small). Here the model counts the ones the build joins to the layer below too.
    CHECK(plan.model.with >= plan.with);
    CHECK(planned_tool_changes(print) == plan.with);
    CHECK(gcode_tool_changes(out) == plan.with);
    CHECK(plan.with < plan.without);
}

TEST_CASE("Shared tool pass S3: the slicing note of a grouped plate", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    {
        // Grouped: the note says how many layers share and the tool changes with and without.
        Print print;
        Model model;
        slice_plate(print, model, shared_config(tower_type), tower_type, shared_pair(20.));
        const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
        REQUIRE(plan.applied);
        const std::vector<std::string> notes = warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges);
        REQUIRE(notes.size() == 1);
        INFO(notes.front());
        CHECK(notes.front().find("share their tool changes") != std::string::npos);
        CHECK(notes.front().find(std::to_string(plan.shared_layers) + " of " + std::to_string(plan.layers) + " layers share") != std::string::npos);
        CHECK(notes.front().find(std::to_string(plan.with) + " tool changes instead of " + std::to_string(plan.without)) != std::string::npos);
        if (print.mixed_layering_extra_tool_changes() == 0)
            CHECK(notes.front().find("whole multiples") == std::string::npos);
    }
    {
        // Too close to share: the extra tool changes, and how far apart the objects would have to stand.
        Print print;
        Model model;
        slice_plate(print, model, shared_config(tower_type), tower_type, shared_pair(1.));
        const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
        CHECK_FALSE(plan.applied);
        CHECK(plan.close_pairs == 1);
        const std::vector<std::string> notes = warnings_of(print, PrintStateBase::SlicingMixedLayeringToolChanges);
        REQUIRE(notes.size() == 1);
        INFO(notes.front());
        CHECK(notes.front().find("extra tool changes") != std::string::npos);
        CHECK(notes.front().find("Objects at least 2 mm apart") != std::string::npos);
    }
}

namespace {

// S3, owner D5: the test plate without a prime tower. printer 0: a Snapmaker U1 (a tool changer, two nozzles here);
// 1: single-extruder multi-material (filament changes between objects); 2: two nozzles that are not a known tool changer.
DynamicPrintConfig no_tower_config(int printer, bool on = true)
{
    DynamicPrintConfig config = shared_gcode_config("type2", on);
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    if (printer != 1) {
        config.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
        config.set_key_value("printer_model", new ConfigOptionString(printer == 0 ? "Snapmaker U1" : "Generic IDEX"));
    }
    return config;
}

std::string slice_no_tower(Print &print, Model &model, const DynamicPrintConfig &config, const std::vector<PlateObject> &objects)
{
    apply_plate(print, model, config, "type2", objects);
    REQUIRE_FALSE(print.has_wipe_tower());
    std::string out;
    REQUIRE_NOTHROW(out = gcode(print));
    REQUIRE_FALSE(out.empty());
    return out;
}

} // namespace

TEST_CASE("Shared tool pass S3: a plate without a prime tower groups when that saves tool changes", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Owner D5: tool changers, and filament changes between objects.
    const int printer = GENERATE(0, 1);
    CAPTURE(printer);
    Print on, off;
    Model on_model, off_model;
    const std::string on_gcode  = slice_no_tower(on, on_model, no_tower_config(printer), shared_pair(20.));
    const std::string off_gcode = slice_no_tower(off, off_model, no_tower_config(printer, false), shared_pair(20.));
    const MixedLayeringSharedPlan &plan = on.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    CHECK(plan.without_tower);
    CHECK(plan.watches_positions);
    CHECK_FALSE(off.tool_ordering().shared_pass().requested);
    CHECK(on.wipe_tower_data().tool_ordering.layer_tools().size() == plan.groups);
    CHECK(gcode_tool_changes(on_gcode) == plan.with);
    CHECK(gcode_tool_changes(off_gcode) == plan.without);
    CHECK(gcode_tool_changes(on_gcode) < gcode_tool_changes(off_gcode));
    // The key off prints today's ordering.
    ToolOrdering today(off, (unsigned int) -1, false, false);
    CHECK(layer_differences(off.wipe_tower_data().tool_ordering.layer_tools(), today.layer_tools()) == 0);
    // Every object extrusion at its own layer's Z, no move below a printed top beside the other object (spike tests 8, 9).
    CHECK(object_extrusions_off_own_layers(on, on_gcode) == 0);
    const LowTravelScan scan = low_travel_scan(on_gcode);
    INFO("first: " << scan.first);
    CHECK(scan.objects == on.objects().size());
    CHECK(scan.violations == 0);
    // The note.
    const std::vector<std::string> notes = warnings_of(on, PrintStateBase::SlicingMixedLayeringToolChanges);
    REQUIRE(notes.size() == 1);
    CHECK(notes.front().find("share their tool changes") != std::string::npos);
    CHECK(warnings_of(off, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
}

TEST_CASE("Shared tool pass S3: without a prime tower, no move below a printed top beside another object", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // Test 9 of the spike on S2's close plates, with the tool change made where the nozzle is (no tower to go to).
    const int printer = GENERATE(0, 1);
    const int index   = GENERATE(0, 3, 6, 7);
    const SharedVariant variant = shared_variants()[size_t(index)];
    CAPTURE(printer, variant.name);
    DynamicPrintConfig config = no_tower_config(printer);
    for (const auto &[key, value] : variant.settings)
        config.set_deserialize_strict(key, value);
    Print print;
    Model model;
    const std::string out = slice_no_tower(print, model, config, variant.objects);
    const MixedLayeringSharedPlan &plan = print.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    CHECK(object_extrusions_off_own_layers(print, out) == 0);
    const LowTravelScan scan = low_travel_scan(out);
    INFO("first: " << scan.first);
    CHECK(scan.objects == print.objects().size());
    CHECK(scan.checked > 0);
    CHECK(scan.violations == 0);
    REQUIRE_FALSE(scan.boxes.empty());
    CHECK(low_travel_scan(doctored(out, scan.boxes.begin()->second, 1)).violations > 0);
}

namespace {

// S3 review (a): for each tool change (a line holding `marker`, the end of the change template), the Z of the first XY
// move after it, the highest Z printed (an XY move extruding) before it, and whether that move starts a grouped visit
// (the Z move before it is the shared pass's "up to the group top", which needs gcode_comments). G91 / G90 followed.
struct ChangeTravel
{
    double travel_z = 0.;
    double top      = 0.;
    bool   grouped  = false;
};

std::vector<ChangeTravel> travels_after_changes(const std::string &gcode, const std::string &marker)
{
    std::vector<ChangeTravel> out;
    std::istringstream        in(gcode);
    double z = 0., top = 0., top_at_change = 0.;
    bool   relative = false, waiting = false, grouped = false;
    for (std::string line; std::getline(in, line);) {
        if (line.find(marker) != std::string::npos) {
            waiting       = true;
            grouped       = false;
            top_at_change = top;
            continue;
        }
        if (line.rfind("G91", 0) == 0) { relative = true; continue; }
        if (line.rfind("G90", 0) == 0) { relative = false; continue; }
        if (line.rfind("G0 ", 0) != 0 && line.rfind("G1 ", 0) != 0)
            continue;
        const size_t      semicolon = line.find(';');
        const std::string code      = line.substr(0, semicolon);
        const std::string comment   = semicolon == std::string::npos ? std::string() : line.substr(semicolon);
        auto word = [&code](char c, double &v) {
            const size_t p = code.find(std::string(" ") + c);
            if (p == std::string::npos)
                return false;
            v = std::atof(code.c_str() + p + 2);
            return true;
        };
        double v = 0., e = 0.;
        const bool xy    = word('X', v) || word('Y', v);
        double     zv    = 0.;
        const bool has_z = word('Z', zv);
        if (has_z)
            z = relative ? z + zv : zv;
        const bool extrudes = word('E', e) && e > 0.;
        if (xy && extrudes)
            top = std::max(top, z);
        else if (has_z && ! xy && waiting)
            grouped = comment.find("shared tool pass: up to the group top") != std::string::npos;
        else if (xy && waiting) {
            out.push_back({z, top_at_change, grouped});
            waiting = false;
        }
    }
    return out;
}

} // namespace

TEST_CASE("Shared tool pass S3: without a prime tower, the travel after a tool change keeps its clearance", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 review (a): the nozzle used to come down to the group top (plus z hop) right after the change and only then
    // travel. Now it travels at the template's Z (an absolute Z the writer read) and at least 3 mm over the group top
    // (a template that lifts relatively, as the U1's does), with z hop and without.
    const int    printer  = GENERATE(0, 1);
    const bool   absolute = GENERATE(true, false);
    const double hop      = GENERATE(0.4, 0.);
    CAPTURE(printer, absolute, hop);
    DynamicPrintConfig config = no_tower_config(printer);
    config.set_key_value("gcode_comments", new ConfigOptionBool(true));
    config.set_key_value("change_filament_gcode",
                         new ConfigOptionString(absolute ? "G1 Z{max_layer_z + 5} F1200\n; S3_CHANGE_END\n" :
                                                           "G91\nG1 Z1.5 F1200\nG90\n; S3_CHANGE_END\n"));
    for (double &value : config.option<ConfigOptionFloats>("z_hop", true)->values)
        value = hop;
    Print print;
    Model model;
    const std::string out = slice_no_tower(print, model, config, shared_pair(20.));
    const MixedLayeringSharedPlan &plan = print.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    size_t grouped = 0, low = 0;
    for (const ChangeTravel &t : travels_after_changes(out, "; S3_CHANGE_END")) {
        if (! t.grouped)
            continue;
        ++grouped;
        // The template's own Z (max_layer_z + 5) where it has one; never under 3 mm over what is printed.
        const double least = t.top + (absolute ? 5. : 3.) - 1e-3;
        if (t.travel_z < least) {
            ++low;
            UNSCOPED_INFO("travel at Z " << t.travel_z << " over a top of " << t.top);
        }
    }
    CHECK(grouped > 0);
    CHECK(low == 0);
    const LowTravelScan scan = low_travel_scan(out);
    CHECK(scan.violations == 0);
}

TEST_CASE("Shared tool pass S3: a real X1C without a prime tower travels at the template's Z after a tool change", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 review (a, g): the Bambu template ends at max_layer_z + 3 (M621 last); the grouped visit after it starts there.
    const MixedMachine &m = MixedX1C;
    PresetBundle &b = mixed_layer_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filaments.front(), true));
    b.filament_presets = {m.filaments.front()};
    b.set_num_filaments(unsigned(m.filaments.size()), std::vector<std::string>{"#E01919", "#1943E0"});
    b.filament_presets = std::vector<std::string>(m.filaments.begin(), m.filaments.end());
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({{"enable_prime_tower", "0"}, {"print_sequence", "by layer"}, {"gcode_comments", "1"}});
    Model model;
    for (size_t i = 0; i < m.layer_heights.size(); ++i) {
        TriangleMesh cube = mesh(TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.3f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("wall_filament", 1);
        object->config.set("sparse_infill_filament", 2);
        object->config.set("solid_infill_filament", 2);
        object->config.set("layer_height", m.layer_heights[i]);
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(m.bed_center.x() + 30. * (double(i) - 0.5 * double(m.layer_heights.size() - 1)), m.bed_center.y(), 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = m.bbl;
    print.apply(model, cfg);
    REQUIRE_FALSE(print.has_wipe_tower());
    std::string out;
    REQUIRE_NOTHROW(out = gcode(print));
    const MixedLayeringSharedPlan &plan = print.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    // (The Bambu template writes T lines of its own, so gcode_tool_changes() does not count its changes.)
    CHECK(plan.with < plan.without);
    size_t grouped = 0, low = 0;
    for (const ChangeTravel &t : travels_after_changes(out, "M621 S")) {
        if (! t.grouped)
            continue;
        ++grouped;
        if (t.travel_z < t.top + 3. - 1e-3) {
            ++low;
            UNSCOPED_INFO("travel at Z " << t.travel_z << " over a top of " << t.top);
        }
    }
    CHECK(grouped > 0);
    CHECK(low == 0);
    CHECK(low_travel_scan(out).violations == 0);
}

TEST_CASE("Shared tool pass S3: Prime tower per object, by layer, keeps the plate tower's clearance", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 review (a2): the box does nothing when printing by layer, where the plate tower is printed; an object 1 mm in
    // front of that tower still groups with nothing.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = shared_gcode_config(tower_type);
    config.set_key_value("prime_tower_per_object", new ConfigOptionBool(true));
    std::vector<PlateObject> objects = shared_pair(20.);
    objects[1].at = Vec2d(32.5, SharedTowerY - 1. - 10.);
    objects[0].at = Vec2d(objects[1].at.x() - 30., objects[1].at.y());
    Print print;
    Model model;
    slice_plate(print, model, config, tower_type, objects);
    REQUIRE(print.has_wipe_tower());
    const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
    INFO("refused: " << plan.refused);
    CHECK(plan.near_tower >= 1);
    CHECK_FALSE(plan.applied);
}

TEST_CASE("Shared tool pass S3: a grouped tower visit un-retracts once, at the tower Z", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 (S2 review leftover) and review (g): a grouped layer reaches the tower above its Z and goes down to it. No
    // un-retract then retract before that descent (G1 E+ / G1 E- / G1 Z), on Type 1 and Type 2.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print;
    Model model;
    const std::string out = slice_plate(print, model, shared_gcode_config(tower_type), tower_type, shared_pair(20.));
    REQUIRE(print.wipe_tower_data().tool_ordering.shared_pass().applied);
    auto kind = [](const std::string &line) {
        // 'u' un-retract, 'r' retract (E alone), 'z' Z alone, '-' anything else.
        if (line.rfind("G1 ", 0) != 0)
            return '-';
        const std::string code = line.substr(0, line.find(';'));
        const bool has_x = code.find(" X") != std::string::npos || code.find(" Y") != std::string::npos;
        const size_t e = code.find(" E"), z = code.find(" Z");
        if (! has_x && e != std::string::npos && z == std::string::npos)
            return code[e + 2] == '-' ? 'r' : 'u';
        if (! has_x && z != std::string::npos && e == std::string::npos)
            return 'z';
        return '-';
    };
    auto pairs_in = [&kind](const std::string &gcode) {
        std::istringstream in(gcode);
        std::vector<char>  kinds;
        for (std::string line; std::getline(in, line);)
            if (! line.empty() && line[0] != ';')
                kinds.push_back(kind(line));
        size_t pairs = 0;
        for (size_t i = 0; i + 2 < kinds.size(); ++i)
            pairs += kinds[i] == 'u' && kinds[i + 1] == 'r' && kinds[i + 2] == 'z';
        return pairs;
    };
    // The key-off G-code of the same plate holds the pairs that are not the shared pass's (S2 wrote one more per group
    // whose tower layer lies below the group top).
    Print off;
    Model off_model;
    const std::string off_out = slice_plate(off, off_model, shared_gcode_config(tower_type, false), tower_type, shared_pair(20.));
    const size_t on_pairs = pairs_in(out), off_pairs = pairs_in(off_out);
    INFO("key on " << on_pairs << ", key off " << off_pairs << ", groups " << print.wipe_tower_data().tool_ordering.shared_pass().shared_groups);
    CHECK(on_pairs <= off_pairs);
}

TEST_CASE("Shared tool pass S3: a tower the estimate thought grouped but the slice did not is reported", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 review (d): the estimate replays the model; when the slice keeps one pass per Z after all (here forced), the
    // tower comes out deeper than the box shown before slicing and the placement notice says so.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    Print print;
    Model model;
    apply_plate(print, model, shared_config(tower_type), tower_type, shared_pair(20.));
    const WipeTowerFootprint estimate = print.estimate_plate_wipe_tower_footprint();
    REQUIRE(estimate.depth < print.estimate_plate_wipe_tower_footprint(false).depth);
    {
        const ToolOrdering::SharedPassDiscardForTests discard;
        REQUIRE_NOTHROW(gcode(print));
    }
    REQUIRE_FALSE(print.wipe_tower_data().tool_ordering.shared_pass().applied);
    INFO("estimated depth " << estimate.depth << ", made " << print.wipe_tower_data().depth);
    REQUIRE(double(print.wipe_tower_data().depth) > estimate.depth + 0.5);
    const std::vector<std::string> notes = warnings_of(print, PrintStateBase::SlicingMixedLayeringTowerPlacement);
    REQUIRE(notes.size() == 1);
    CHECK(notes.front().find("larger than shown before slicing") != std::string::npos);
}

TEST_CASE("Shared tool pass S3: a pause or a skirt change after slicing plans the groups again", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // S3 review (c): a custom G-code alone invalidates only the export, a skirt change only the skirt; the groups depend
    // on both (a Z holding a custom G-code stays alone; a tall skirt refuses them).
    const bool tower = GENERATE(true, false);
    CAPTURE(tower);
    const DynamicPrintConfig base = tower ? shared_gcode_config("type2") : no_tower_config(0);
    auto plan_of = [tower](Print &print) -> const MixedLayeringSharedPlan & {
        return tower ? print.wipe_tower_data().tool_ordering.shared_pass() : print.tool_ordering().shared_pass();
    };
    auto slice = [tower](Print &print, Model &model, const DynamicPrintConfig &config) {
        if (tower)
            slice_plate(print, model, config, "type2", shared_pair(20.));
        else
            slice_no_tower(print, model, config, shared_pair(20.));
    };
    SECTION("a pause added in the preview")
    {
        Print print;
        Model model;
        slice(print, model, base);
        const MixedLayeringSharedPlan &before = plan_of(print);
        REQUIRE(before.applied);
        CHECK(before.watches_config);
        // A pause at a member's Z (the top of the first group), where S2 review (g) keeps the Z alone.
        double z = 0.;
        for (const LayerTools &lt : print.wipe_tower_data().tool_ordering.layer_tools())
            if (lt.shared_pass()) {
                z = lt.top_z();
                break;
            }
        REQUIRE(z > 0.);
        auto reaching = [&print](double z) {
            size_t n = 0;
            for (const LayerTools &lt : print.wipe_tower_data().tool_ordering.layer_tools())
                n += lt.shared_pass() && lt.print_z < z - 1e-6 && lt.top_z() > z - 1e-6;
            return n;
        };
        REQUIRE(reaching(z) == 1);
        CustomGCode::Info info = model.get_curr_plate_custom_gcodes();
        info.gcodes.push_back(CustomGCode::Item{z, CustomGCode::PausePrint, 1, "", ""});
        model.plates_custom_gcodes[model.curr_plate_index] = info;
        print.apply(model, base);
        CHECK_FALSE(print.is_step_done(psWipeTower));
        REQUIRE_NOTHROW(gcode(print));
        CHECK(plan_of(print).applied);
        CHECK(reaching(z) == 0);
    }
    SECTION("a skirt three layers tall")
    {
        DynamicPrintConfig config = base;
        Print print;
        Model model;
        slice(print, model, config);
        REQUIRE(plan_of(print).applied);
        config.set_deserialize_strict({{"skirt_loops", "1"}, {"skirt_height", "3"}});
        print.apply(model, config);
        CHECK_FALSE(print.is_step_done(psWipeTower));
        REQUIRE_NOTHROW(gcode(print));
        CHECK_FALSE(plan_of(print).applied);
        CHECK(plan_of(print).refused.find("skirt") != std::string::npos);
    }
}

TEST_CASE("Shared tool pass S3: plates without a prime tower that keep their layers", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // One filament (owner D5), one layer height, objects too close, and two nozzles that are not a known tool changer: the
    // G-code is the key-off G-code but for the key's own line.
    const int variant = GENERATE(0, 1, 2, 3);
    CAPTURE(variant);
    std::vector<PlateObject> objects = variant == 1 ? shared_pair(20., 0.20, 0.20) : shared_pair(variant == 2 ? 1. : 20.);
    if (variant == 0)
        for (PlateObject &object : objects)
            object.wall = object.infill = 1;
    const int printer = variant == 3 ? 2 : 0;
    Print on, off;
    Model on_model, off_model;
    const std::string on_gcode  = slice_no_tower(on, on_model, no_tower_config(printer), objects);
    const std::string off_gcode = slice_no_tower(off, off_model, no_tower_config(printer, false), objects);
    const MixedLayeringSharedPlan &plan = on.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    CHECK_FALSE(plan.applied);
    if (variant == 2)
        CHECK(plan.close_pairs == 1);
    if (variant == 3)
        CHECK(plan.refused.find("second nozzle") != std::string::npos);
    CHECK(layer_differences(off.wipe_tower_data().tool_ordering.layer_tools(), on.wipe_tower_data().tool_ordering.layer_tools()) == 0);
    CHECK(warnings_of(on, PrintStateBase::SlicingMixedLayeringToolChanges).empty());
    std::string  first;
    const size_t differ = gcode_differences(on_gcode, off_gcode, first);
    INFO("first difference at line " << first);
    CHECK(differ == 0);
}

TEST_CASE("Shared tool pass S3: the groups are planned again when an object or the tower moves", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // An instance move alone invalidates only the skirt and the G-code, a tower move only the skirt; a grouped plate's
    // ordering was planned with the clearance where they stood.
    SECTION("an object moves next to the other, no tower")
    {
        const DynamicPrintConfig config = no_tower_config(0);
        Print print;
        Model model;
        slice_no_tower(print, model, config, shared_pair(20.));
        REQUIRE(print.tool_ordering().shared_pass().applied);
        // The coarse cube 1 mm from the fine one.
        ModelInstance *instance = model.objects[1]->instances.front();
        instance->set_offset(X, instance->get_offset(X) - 19.);
        model.objects[1]->invalidate_bounding_box();
        print.apply(model, config);
        CHECK_FALSE(print.is_step_done(psWipeTower));
        REQUIRE_NOTHROW(gcode(print));
        CHECK_FALSE(print.tool_ordering().shared_pass().applied);
        CHECK(print.tool_ordering().shared_pass().close_pairs == 1);
    }
    SECTION("the tower moves next to an object")
    {
        DynamicPrintConfig config = shared_gcode_config("type2");
        Print print;
        Model model;
        std::vector<PlateObject> objects = shared_pair(10.);
        objects[1].at = Vec2d(32.5, SharedTowerY - 25. - 10.);
        objects[0].at = Vec2d(objects[1].at.x() - 30., objects[1].at.y());
        slice_plate(print, model, config, "type2", objects);
        REQUIRE(print.wipe_tower_data().tool_ordering.shared_pass().applied);
        // The tower's front edge 1 mm behind the coarse cube.
        config.option<ConfigOptionFloats>("wipe_tower_y")->values = {SharedTowerY - 24.};
        print.apply(model, config);
        CHECK_FALSE(print.is_step_done(psWipeTower));
        REQUIRE_NOTHROW(gcode(print));
        const MixedLayeringSharedPlan &plan = print.wipe_tower_data().tool_ordering.shared_pass();
        CHECK(plan.near_tower >= 1);
        CHECK_FALSE(plan.applied);
    }
    SECTION("a plate of one layer height keeps its tower step")
    {
        const DynamicPrintConfig config = shared_config("type2");
        Print print;
        Model model;
        slice_plate(print, model, config, "type2", shared_pair(20., 0.20, 0.20));
        REQUIRE_FALSE(print.tool_ordering().shared_pass().watches_positions);
        ModelInstance *instance = model.objects[1]->instances.front();
        instance->set_offset(X, instance->get_offset(X) + 5.);
        model.objects[1]->invalidate_bounding_box();
        print.apply(model, config);
        CHECK(print.is_step_done(psWipeTower));
    }
}

TEST_CASE("Shared tool pass S3: a Snapmaker U1 with its prime tower off groups the two-colour plate", "[WipeTower][MixedLayerHeights][SharedToolPass]")
{
    // The owner's case on the real U1 profile: 0.12 + 0.20, PLA + PETG, no tower.
    const MixedMachine &m = MixedU1;
    PresetBundle &b = mixed_layer_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filaments.front(), true));
    b.filament_presets = {m.filaments.front()};
    b.set_num_filaments(unsigned(m.filaments.size()), std::vector<std::string>{"#E01919", "#1943E0"});
    b.filament_presets = std::vector<std::string>(m.filaments.begin(), m.filaments.end());
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({{"enable_prime_tower", "0"}, {"print_sequence", "by layer"}});
    Model model;
    for (size_t i = 0; i < m.layer_heights.size(); ++i) {
        TriangleMesh cube = mesh(TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.3f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("wall_filament", 1);
        object->config.set("sparse_infill_filament", 2);
        object->config.set("solid_infill_filament", 2);
        object->config.set("layer_height", m.layer_heights[i]);
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(m.bed_center.x() + 30. * (double(i) - 0.5 * double(m.layer_heights.size() - 1)), m.bed_center.y(), 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
    Print print;
    print.apply(model, cfg);
    REQUIRE_FALSE(print.has_wipe_tower());
    const StringObjectException error = print.validate();
    INFO("validate: " << error.string);
    REQUIRE(error.string.empty());
    std::string out;
    REQUIRE_NOTHROW(out = gcode(print));
    const MixedLayeringSharedPlan &plan = print.tool_ordering().shared_pass();
    INFO("refused: " << plan.refused);
    REQUIRE(plan.applied);
    CHECK(plan.without_tower);
    CHECK(gcode_tool_changes(out) == plan.with);
    CHECK(plan.with < plan.without);
    WARN("U1 without a tower: " << plan.layers << " layers -> " << plan.groups << ", tool changes " << plan.without << " -> " << plan.with);
}
