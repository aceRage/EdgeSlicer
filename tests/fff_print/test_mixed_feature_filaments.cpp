// Mixed filaments in "Filament for Features" (phase 1: Walls / Outer wall). A part, a height range or the process can
// set wall_filament / outer_wall_filament to a mixed row (a virtual id after the physical filaments) while the
// infill stays on a physical filament. The walls print the row's physical pick per whole layer (a ratio row alternates
// as on a part, a two-colour Z gradient follows its ramp by height), only physical T commands reach the G-code, the
// infill keeps its own filament and the region is not pulled into a Local-Z sub-layer plan.

#include <catch2/catch.hpp>

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/MixedFilamentConfigRemap.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

struct FeatmixAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    FeatmixAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~FeatmixAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

// The mixed row is virtual filament 4: A = filament 1 (red), B = filament 2 (blue). Filament 3 (white) prints the
// infill. Tool changer (no shared nozzle); a prime tower when asked ("" none, "type1" or "type2").
struct FeatmixOptions
{
    bool        gradient { false };
    bool        sublayer { false }; // enable_mixed_color_sublayer
    std::string tower;
};

DynamicPrintConfig featmix_config(const FeatmixOptions &opt)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#0000FF", "#FFFFFF" };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4, 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height")->values  = { 0.04, 0.04, 0.04 };
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    for (const char *key : { "line_width", "initial_layer_line_width", "outer_wall_line_width", "inner_wall_line_width",
                             "top_surface_line_width", "sparse_infill_line_width", "internal_solid_infill_line_width" })
        if (auto *o = config.option<ConfigOptionFloatOrPercent>(key); o != nullptr) {
            o->value   = 0.42;
            o->percent = false;
        }
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "use_relative_e_distances", "1" },
        { "layer_change_gcode", "G92 E0" },
        { "enable_mixed_color_sublayer", opt.sublayer ? "1" : "0" },
        { "dithering_local_z_mode", "0" },
        { "wall_loops", "2" },
        { "sparse_infill_density", "20%" },
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "15" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    if (opt.tower == "type1")
        config.set_deserialize_strict({ { "wipe_tower_type", "type1" }, { "filament_map", "1,2,3" }, { "prime_tower_width", "35" } });
    else if (opt.tower == "type2")
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" } });
    config.option<ConfigOptionBool>("enable_prime_tower")->value = !opt.tower.empty();

    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FF0000", "#0000FF", "#FFFFFF" });
    MixedFilament &row   = mgr.mixed_filaments().back();
    row.gradient_enabled = opt.gradient;
    row.gradient_start   = 0.8f;
    row.gradient_end     = 0.2f;
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
    return config;
}

// A 10 x 10 x `height` cube at x 100..110 (centre 105) on filament 3; `keys` set on its part.
ModelObject *featmix_cube(Model &model, double height, const std::map<std::string, int> &keys)
{
    ModelObject *object = model.add_object();
    object->name        = "featmix_cube";
    ModelVolume *v      = object->add_volume(TriangleMesh(its_make_cube(10., 10., height)));
    v->config.set("extruder", 3);
    for (const auto &[key, value] : keys)
        v->config.set(key, value);
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    return object;
}

std::string featmix_slice(Print &print, Model &model, const DynamicPrintConfig &config, const FeatmixOptions &opt)
{
    print.apply(model, config);
    print.apply(model, config);
    if (opt.tower == "type1")
        print.is_BBL_printer() = true;
    const StringObjectException err = print.validate();
    INFO(err.string);
    REQUIRE(err.string.empty());
    print.set_status_silent();
    std::string gcode = Test::gcode(print);
    REQUIRE(print.has_wipe_tower() == !opt.tower.empty());
    return gcode;
}

// Extrusion per tool of each object layer, by feature: outer wall, inner wall, infill (sparse + internal solid).
struct FeatmixLayer
{
    std::map<int, double> outer, inner, infill;
};

struct FeatmixGcode
{
    std::vector<FeatmixLayer> layers;
    std::set<int>             tools; // every T<n> command
};

FeatmixGcode featmix_parse(const std::string &gcode, double object_x = 105.)
{
    FeatmixGcode       out;
    const std::string  layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    const std::string  type_tag  = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    int                layer     = -1;
    int                tool      = -1;
    std::string        type;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(layer_tag, 0) == 0) {
            ++layer;
            continue;
        }
        if (line.rfind(type_tag, 0) == 0) {
            type = line.substr(type_tag.size());
            continue;
        }
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1]))) {
            tool = std::atoi(line.c_str() + 1);
            out.tools.insert(tool);
            continue;
        }
        if (layer < 0 || tool < 0 || line.rfind("G1 ", 0) != 0)
            continue;
        const size_t xpos = line.find(" X");
        const size_t epos = line.find(" E");
        if (xpos == std::string::npos || epos == std::string::npos)
            continue;
        const double x = std::atof(line.c_str() + xpos + 2);
        const double e = std::atof(line.c_str() + epos + 2);
        if (e <= 0. || std::abs(x - object_x) > 8.)
            continue;
        if (out.layers.size() <= size_t(layer))
            out.layers.resize(size_t(layer) + 1);
        FeatmixLayer &l = out.layers[size_t(layer)];
        if (type == "Outer wall")
            l.outer[tool] += e;
        else if (type == "Inner wall")
            l.inner[tool] += e;
        else if (type == "Sparse infill" || type == "Internal solid infill")
            l.infill[tool] += e;
    }
    return out;
}

// The one tool that printed `m`, or -1 if none or several.
int only_tool(const std::map<int, double> &m)
{
    return m.size() == 1 ? m.begin()->first : -1;
}

bool only_physical_tools(const FeatmixGcode &g)
{
    return std::all_of(g.tools.begin(), g.tools.end(), [](int t) { return t >= 0 && t < 3; });
}

void check_tower_continuity(const Print &print)
{
    if (!print.has_wipe_tower())
        return;
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes)
        for (size_t i = 1; i < layer.size(); ++i)
            CHECK(layer[i].initial_tool == layer[i - 1].new_tool);
}

// The whole-layer picks of a 0.8 -> 0.2 ramp over the object's layers: tool 0 (A) or 1 (B).
std::vector<int> expected_gradient_tools(const PrintObject &object)
{
    std::vector<double> heights;
    for (const Layer *layer : object.layers())
        heights.push_back(layer->height);
    const std::vector<uint8_t> picks = mixed_z_gradient_layer_picks(0.8, 0.2, heights);
    std::vector<int>           tools;
    for (uint8_t p : picks)
        tools.push_back(p != 0 ? 0 : 1);
    return tools;
}

} // namespace

TEST_CASE("Mixed feature filaments: a 50/50 row on the walls alternates the walls, the infill keeps its filament",
          "[MixedFeatureFilaments][Slice]")
{
    const FeatmixAutoGenerateOff auto_generate_off;
    FeatmixOptions               opt;
    opt.sublayer = GENERATE(false, true);
    opt.tower    = GENERATE(as<std::string>{}, "", "type2");
    INFO("sublayer key " << opt.sublayer << ", prime tower '" << opt.tower << "'");
    Print             print;
    Model             model;
    featmix_cube(model, 6., { { "wall_filament", 4 } });
    const std::string  gcode = featmix_slice(print, model, featmix_config(opt), opt);
    const PrintObject &object = *print.objects().front();
    // The walls-only row does not make the region a Local-Z mixed region.
    CHECK(object.local_z_intervals().empty());

    const FeatmixGcode g = featmix_parse(gcode);
    CHECK(only_physical_tools(g));
    REQUIRE(g.layers.size() == object.layer_count());
    size_t on_a = 0;
    for (size_t i = 0; i < g.layers.size(); ++i) {
        INFO("layer " << i);
        const FeatmixLayer &l     = g.layers[i];
        const int           outer = only_tool(l.outer);
        const int           inner = only_tool(l.inner);
        REQUIRE((outer == 0 || outer == 1));
        CHECK(inner == outer); // outer wall 0 follows the walls
        // The row's pick for this layer, as the slicer resolves it for a part on the row.
        const Layer *layer = object.get_layer(int(i));
        const unsigned int pick = print.mixed_filament_manager().resolve(4, 3, int(i), float(layer->print_z), float(layer->height), false, &object);
        CHECK(outer == int(pick) - 1);
        if (!l.infill.empty())
            CHECK(only_tool(l.infill) == 2);
        if (outer == 0)
            ++on_a;
    }
    const double share_a = double(on_a) / double(g.layers.size());
    CHECK(std::abs(share_a - 0.5) <= 0.1);
    check_tower_continuity(print);
}

TEST_CASE("Mixed feature filaments: a gradient row on the walls follows the ramp by height", "[MixedFeatureFilaments][Slice][ZGradient]")
{
    const FeatmixAutoGenerateOff auto_generate_off;
    FeatmixOptions               opt;
    opt.gradient = true;
    opt.sublayer = GENERATE(false, true);
    opt.tower    = GENERATE(as<std::string>{}, "", "type2");
    INFO("sublayer key " << opt.sublayer << ", prime tower '" << opt.tower << "'");
    Print             print;
    Model             model;
    featmix_cube(model, 10., { { "wall_filament", 4 } });
    const std::string  gcode  = featmix_slice(print, model, featmix_config(opt), opt);
    const PrintObject &object = *print.objects().front();
    CHECK(object.local_z_intervals().empty());

    const FeatmixGcode     g        = featmix_parse(gcode);
    const std::vector<int> expected = expected_gradient_tools(object);
    CHECK(only_physical_tools(g));
    REQUIRE(g.layers.size() == expected.size());
    for (size_t i = 0; i < g.layers.size(); ++i) {
        INFO("layer " << i);
        const FeatmixLayer &l = g.layers[i];
        CHECK(only_tool(l.outer) == expected[i]);
        CHECK(only_tool(l.inner) == expected[i]);
        if (!l.infill.empty())
            CHECK(only_tool(l.infill) == 2);
    }
    // More A at the bottom than at the top.
    const size_t half  = expected.size() / 2;
    const auto   count = [&](size_t from, size_t to) { return std::count(expected.begin() + from, expected.begin() + to, 0); };
    CHECK(count(0, half) > count(half, expected.size()));
    check_tower_continuity(print);
}

TEST_CASE("Mixed feature filaments: a gradient outer wall around physical inner walls", "[MixedFeatureFilaments][Slice][ZGradient]")
{
    const FeatmixAutoGenerateOff auto_generate_off;
    FeatmixOptions               opt;
    opt.gradient = true;
    opt.tower    = GENERATE(as<std::string>{}, "", "type1");
    INFO("prime tower '" << opt.tower << "'");
    Print             print;
    Model             model;
    featmix_cube(model, 10., { { "outer_wall_filament", 4 } });
    const std::string  gcode  = featmix_slice(print, model, featmix_config(opt), opt);
    const PrintObject &object = *print.objects().front();
    CHECK(object.local_z_intervals().empty());

    const FeatmixGcode     g        = featmix_parse(gcode);
    const std::vector<int> expected = expected_gradient_tools(object);
    CHECK(only_physical_tools(g));
    REQUIRE(g.layers.size() == expected.size());
    for (size_t i = 0; i < g.layers.size(); ++i) {
        INFO("layer " << i);
        const FeatmixLayer &l = g.layers[i];
        CHECK(only_tool(l.outer) == expected[i]);
        CHECK(only_tool(l.inner) == 2);
        if (!l.infill.empty())
            CHECK(only_tool(l.infill) == 2);
    }
    check_tower_continuity(print);
}

// The owner's case (2026-12-08): a part on a gradient row, and a height range near the top that prints the inner walls
// in a physical grey while the outer wall keeps the gradient.
TEST_CASE("Mixed feature filaments: a height range puts physical inner walls inside a gradient part", "[MixedFeatureFilaments][Slice][ZGradient]")
{
    const FeatmixAutoGenerateOff auto_generate_off;
    FeatmixOptions               opt;
    opt.gradient = true;
    opt.sublayer = GENERATE(false, true);
    INFO("sublayer key " << opt.sublayer);
    Print        print;
    Model        model;
    ModelObject *object = featmix_cube(model, 10., {});
    object->volumes.front()->config.set("extruder", 4); // the whole part on the gradient row
    DynamicPrintConfig range;
    range.set_key_value("wall_filament", new ConfigOptionInt(3));
    range.set_key_value("outer_wall_filament", new ConfigOptionInt(4));
    object->layer_config_ranges[t_layer_height_range{ 6., 8. }].assign_config(std::move(range));
    const std::string  gcode = featmix_slice(print, model, featmix_config(opt), opt);
    const PrintObject &po    = *print.objects().front();

    const FeatmixGcode g = featmix_parse(gcode);
    CHECK(only_physical_tools(g));
    REQUIRE(g.layers.size() == po.layer_count());
    for (size_t i = 0; i < g.layers.size(); ++i) {
        const Layer *layer = po.get_layer(int(i));
        const double z     = layer->print_z;
        INFO("layer " << i << " z " << z);
        const FeatmixLayer &l = g.layers[i];
        REQUIRE(!l.outer.empty());
        // The outer wall prints the row's components everywhere.
        for (const auto &[tool, e] : l.outer)
            CHECK((tool == 0 || tool == 1));
        if (z > 6. + EPSILON && z < 8. - EPSILON) {
            // Inside the range the inner walls are grey, and each layer's outer wall is one component.
            CHECK(only_tool(l.inner) == 2);
            CHECK(only_tool(l.outer) >= 0);
        } else if (z < 5.9 || z > 8.1) {
            for (const auto &[tool, e] : l.inner)
                CHECK((tool == 0 || tool == 1));
        }
    }
}

// A modifier volume sets the walls to the mixed row inside its box: only the walls it covers change.
TEST_CASE("Mixed feature filaments: a modifier puts a mixed row on the walls it covers", "[MixedFeatureFilaments][Slice]")
{
    const FeatmixAutoGenerateOff auto_generate_off;
    FeatmixOptions               opt;
    Print                        print;
    Model                        model;
    ModelObject                 *object = featmix_cube(model, 6., {});
    // The modifier covers the whole footprint from z = 3 up (volumes are centred on their geometry: the part's centre
    // is at 5, 5, 3, the modifier's at 5, 5, 5).
    ModelVolume *modifier = object->add_volume(TriangleMesh(its_make_cube(14., 14., 4.)), ModelVolumeType::PARAMETER_MODIFIER);
    modifier->set_offset(Vec3d(5., 5., 5.));
    modifier->config.set("wall_filament", 4);
    const std::string  gcode = featmix_slice(print, model, featmix_config(opt), opt);
    const PrintObject &po    = *print.objects().front();
    CHECK(po.local_z_intervals().empty());

    const FeatmixGcode g = featmix_parse(gcode);
    CHECK(only_physical_tools(g));
    REQUIRE(g.layers.size() == po.layer_count());
    size_t mixed_layers = 0;
    for (size_t i = 0; i < g.layers.size(); ++i) {
        const double z = po.get_layer(int(i))->print_z;
        INFO("layer " << i << " z " << z);
        const FeatmixLayer &l = g.layers[i];
        if (z < 2.9) {
            CHECK(only_tool(l.outer) == 2);
        } else if (z > 3.3) {
            const int outer = only_tool(l.outer);
            CHECK((outer == 0 || outer == 1));
            ++mixed_layers;
        }
        if (!l.infill.empty())
            CHECK(only_tool(l.infill) == 2);
    }
    CHECK(mixed_layers > 0);
}

// Deleting filaments or mixed rows renumbers or drops a mixed row on the outer wall like any other feature key.
TEST_CASE("Mixed feature filaments: the outer wall key follows the deletion remap", "[MixedFeatureFilaments]")
{
    // Old ids 1..5 (3 physical + 2 rows); row 4 is deleted, row 5 becomes 4.
    const std::vector<unsigned int> remap { 0, 1, 2, 3, 0, 4 };
    ModelConfig config;
    config.set("outer_wall_filament", 5);
    config.set("wall_filament", 4);
    remap_model_config_filament_ids(config, remap, 4);
    CHECK(config.opt_int("outer_wall_filament") == 4);
    CHECK_FALSE(config.has("wall_filament"));
    ModelConfig follow;
    follow.set("outer_wall_filament", 0);
    remap_model_config_filament_ids(follow, remap, 4);
    CHECK(follow.opt_int("outer_wall_filament") == 0);
}

TEST_CASE("Mixed feature filaments: the walls list offers whole-layer rows only", "[MixedFeatureFilaments]")
{
    MixedFilament plain;
    CHECK(mixed_row_is_wall_feature_filament(plain));
    MixedFilament gradient;
    gradient.gradient_enabled = true;
    CHECK(mixed_row_is_wall_feature_filament(gradient));
    MixedFilament stops;
    stops.gradient_enabled = true;
    stops.gradient_stops   = { { 1, 0.f, 0.2f }, { 2, 0.4f, 0.6f }, { 3, 0.8f, 1.f } };
    CHECK_FALSE(mixed_row_is_wall_feature_filament(stops));
    MixedFilament dots;
    dots.distribution_mode = int(MixedFilament::SameLayerPointillisme);
    CHECK_FALSE(mixed_row_is_wall_feature_filament(dots));
    MixedFilament gone;
    gone.deleted = true;
    CHECK_FALSE(mixed_row_is_wall_feature_filament(gone));
}
