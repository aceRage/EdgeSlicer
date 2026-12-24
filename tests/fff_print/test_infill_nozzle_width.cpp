// Adaptive cubic, support cubic and lightning infill on printers with nozzles of several sizes. Their octree and trees are
// spaced for one line width, and a width in percent or an automatic one used to be taken of the largest nozzle of the
// printer, whichever nozzle printed the infill: a 0.4 next to a 0.8 printed half of the set density.

#include <catch2/catch.hpp>

#include <string>
#include <utility>
#include <vector>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Fill/Lightning/Generator.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;

namespace {

using Options = std::vector<std::pair<std::string, std::string>>;

// mm of sparse infill path at least 2 mm away from the middle of the box.
struct Halves
{
    double left { 0. };
    double right { 0. };
};

DynamicPrintConfig box_config(const std::string &nozzles, size_t filaments, const Options &options)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(unsigned(filaments));
    config.set_deserialize_strict({
        { "nozzle_diameter", nozzles },
        { "single_extruder_multi_material", "0" },
        { "enable_prime_tower", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        // the walls stay the same whatever the nozzles are
        { "line_width", "0" },
        { "outer_wall_line_width", "0.45" },
        { "inner_wall_line_width", "0.45" },
        { "internal_solid_infill_line_width", "0.45" },
        { "top_surface_line_width", "0.45" },
        { "initial_layer_line_width", "0.5" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "top_shell_thickness", "0" },
        { "bottom_shell_thickness", "0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
    });
    for (const auto &o : options)
        config.set_deserialize_strict(o.first, o.second);
    return config;
}

// A 40 x 40 x 12 mm box whose half at x > 0 prints its sparse infill with another filament.
void add_box(Model &model, int filament, int right_filament)
{
    ModelObject *object = model.add_object();
    object->add_volume(TriangleMesh(its_make_cube(40., 40., 12.)), ModelVolumeType::MODEL_PART, false)->set_offset(Vec3d(-20., -20., 0.));
    object->config.set("extruder", 1);
    object->config.set("sparse_infill_filament", filament);
    ModelVolume *modifier = object->add_volume(TriangleMesh(its_make_cube(40., 60., 30.)), ModelVolumeType::PARAMETER_MODIFIER, false);
    modifier->set_offset(Vec3d(0., -30., -5.));
    modifier->config.set("sparse_infill_filament", right_filament);
    object->add_instance();
    object->ensure_on_bed();
}

Halves sparse_length(const Print &print)
{
    Halves out;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill) {
                    Polylines polylines;
                    entity->collect_polylines(polylines);
                    for (const Polyline &pl : polylines)
                        for (const Point &pt : pl.equally_spaced_points(scale_(0.2)))
                            // Object coordinates have the object's middle at the origin.
                            if (const double x = unscale<double>(pt.x()); x < -2.)
                                out.left += 0.2;
                            else if (x > 2.)
                                out.right += 0.2;
                }
    return out;
}

// Every infill path of each layer, sparse and solid.
std::vector<Polylines> fill_paths(const Print &print)
{
    std::vector<Polylines> out;
    for (const Layer *layer : print.objects().front()->layers()) {
        out.emplace_back();
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                entity->collect_polylines(out.back());
    }
    return out;
}

Halves slice_box(const DynamicPrintConfig &config, int filament, int right_filament)
{
    Print print;
    Model model;
    add_box(model, filament, right_filament);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    return sparse_length(print);
}

Options infill(const std::string &pattern, const std::string &width)
{
    return { { "sparse_infill_pattern", pattern }, { "sparse_infill_density", "15%" }, { "sparse_infill_line_width", width } };
}

} // namespace

TEST_CASE("Infill is as dense on each nozzle as on a printer with that nozzle only", "[Fill][InfillNozzleWidth][Regression]")
{
    const std::string pattern = GENERATE(std::string("adaptivecubic"), std::string("supportcubic"), std::string("lightning"));
    const std::string width   = GENERATE(std::string("110%"), std::string("0"), std::string("0.5"));
    CAPTURE(pattern, width);
    const Options options = infill(pattern, width);

    // The left half with the 0.4, the right half with the 0.8.
    const Halves small = slice_box(box_config("0.4,0.4", 2, options), 1, 2);
    // On mixed nozzles a width in mm is meant for the 0.4 and scaled for the other nozzle (nozzle_width_for()).
    const Halves large = slice_box(box_config("0.8,0.8", 2, infill(pattern, width == "0.5" ? "1" : width)), 1, 2);
    const Halves mixed = slice_box(box_config("0.4,0.8", 2, options), 1, 2);
    REQUIRE(small.left > 200.);
    REQUIRE(large.right > 100.);
    REQUIRE(small.right > 1.5 * large.right);
    CHECK(mixed.left == Approx(small.left).epsilon(0.06));
    CHECK(mixed.right == Approx(large.right).epsilon(0.06));

    // And the other way round, so the first region is the one with the large nozzle.
    const Halves swapped = slice_box(box_config("0.4,0.8", 2, options), 2, 1);
    CHECK(swapped.left == Approx(large.left).epsilon(0.06));
    CHECK(swapped.right == Approx(small.right).epsilon(0.06));
}

TEST_CASE("An automatic infill width is the default line width, for the octree as for the lines", "[Fill][InfillNozzleWidth]")
{
    Options by_default = infill("adaptivecubic", "0");
    by_default.push_back({ "line_width", "0.6" });
    const Halves own = slice_box(box_config("0.4,0.4", 2, infill("adaptivecubic", "0.6")), 1, 2);
    CHECK(slice_box(box_config("0.4,0.4", 2, by_default), 1, 2).left == Approx(own.left).epsilon(0.01));
}

TEST_CASE("Infill of a mixed filament is spaced for its finest nozzle", "[Fill][InfillNozzleWidth][MixedFilament]")
{
    const std::string pattern = GENERATE(std::string("adaptivecubic"), std::string("lightning"));
    CAPTURE(pattern);
    const Options        options = infill(pattern, "110%");
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 2, 50, { "#FF0000", "#0000FF" });
    DynamicPrintConfig config = box_config("0.4,0.8", 2, options);
    config.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));

    Print print;
    Model model;
    // Filament 3 alternates filaments 1 and 2. Next to it filament 2, so on every other layer both halves print with it.
    add_box(model, 3, 2);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    const PrintObject &object = *print.objects().front();
    double             finest = 0.;
    for (size_t i = 0; i < object.num_printing_regions(); ++ i)
        if (object.printing_region(i).config().sparse_infill_filament.value == 3)
            finest = object.printing_region(i).sparse_infill_width(object);
    CHECK(finest == Approx(0.44));

    const Halves mixed = sparse_length(print);
    CHECK(mixed.left == Approx(slice_box(box_config("0.4,0.4", 2, options), 1, 2).left).epsilon(0.06));
    CHECK(mixed.right == Approx(slice_box(box_config("0.8,0.8", 2, options), 1, 2).right).epsilon(0.06));
}

TEST_CASE("Infill follows a filament that the grouping of the last slice moved to another nozzle", "[Fill][InfillNozzleWidth][Invalidation]")
{
    const std::string pattern = GENERATE(std::string("adaptivecubic"), std::string("lightning"));
    CAPTURE(pattern);
    // Three filaments on two nozzles: the map decides. Filament 3 prints the infill of both halves.
    DynamicPrintConfig config = box_config("0.4,0.8", 3, infill(pattern, "110%"));
    config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2, 2 };
    DynamicPrintConfig moved = config;
    moved.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2, 1 };
    const Halves on_large = slice_box(config, 3, 3);
    const Halves on_small = slice_box(moved, 3, 3);
    REQUIRE(on_small.left > 1.5 * on_large.left);

    Print print;
    Model model;
    add_box(model, 3, 3);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    CHECK(sparse_length(print).left == Approx(on_large.left).epsilon(0.001));

    // What ToolOrdering writes when it groups the filaments of an automatic map.
    const_cast<PrintConfig &>(print.config()).filament_map.values = { 1, 2, 1 };
    // A change that redoes the infill lines, but not the surfaces they fill.
    config.set_deserialize_strict("infill_anchor_max", "5");
    moved.set_deserialize_strict("infill_anchor_max", "5");
    print.apply(model, config);
    REQUIRE(print.config().filament_map.values == std::vector<int>{ 1, 2, 1 });
    REQUIRE(print.objects().front()->is_step_done(posPrepareInfill));
    REQUIRE_FALSE(print.objects().front()->is_step_done(posInfill));
    print.process();

    // Path by path what a slice that starts with the new map gives.
    Print fresh;
    Model fresh_model;
    add_box(fresh_model, 3, 3);
    fresh.apply(fresh_model, moved);
    fresh.set_status_silent();
    fresh.process();
    CHECK(sparse_length(print).left == Approx(sparse_length(fresh).left).epsilon(0.001));
    const std::vector<Polylines> paths       = fill_paths(print);
    const std::vector<Polylines> fresh_paths = fill_paths(fresh);
    REQUIRE(paths.size() == fresh_paths.size());
    size_t different = 0;
    for (size_t i = 0; i < paths.size(); ++ i)
        if (paths[i] != fresh_paths[i])
            ++ different;
    CHECK(different == 0);
}

TEST_CASE("Lightning support is spaced for the nozzle of the support filament", "[Fill][InfillNozzleWidth][Support]")
{
    DynamicPrintConfig config = box_config("0.4,0.8", 2, infill("lightning", "110%"));
    Print              print;
    Model              model;
    add_box(model, 1, 1);
    model.objects.front()->config.set("support_filament", GENERATE(0, 1, 2));
    print.apply(model, config);
    std::vector<Polygons> none;
    PrintObject          *object = print.get_object(0);
    const FillLightning::Generator generator(object, none, none, []() {});
    // 0 is the first filament, as for the width of the support lines.
    CHECK(unscale<double>(generator.infilll_extrusion_width()) == Approx(object->config().support_filament.value == 2 ? 0.88 : 0.44));
}
