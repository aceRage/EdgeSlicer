#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "libslic3r/libslic3r.h"
#include "libslic3r/AABBTreeLines.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Line.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Surface.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

// Ported from OrcaSlicer #17885 (Edge has no belt_printer key). The Low RAM copy is covered in
// test_low_ram_release.cpp ("A released print keeps the first-layer bbox of all instances").
TEST_CASE("First-layer bounding box covers all instances of a print object", "[PrintObject][Regression]")
{
    const bool brim = GENERATE(false, true);
    INFO("brim: " << brim);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               0.2 },
        { "initial_layer_print_height", 0.2 },
        { "print_sequence",             "by layer" },
        { "brim_type",                  brim ? "outer_only" : "no_brim" },
        { "brim_width",                 5 },
        { "skirt_loops",                0 },
    });

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    ModelObject *object = model.objects.front();
    object->instances.front()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    print.apply(model, config);
    print.process();
    REQUIRE(print.objects().size() == 1);
    REQUIRE(print.objects().front()->instances().size() == 1);
    REQUIRE(print.objects().front()->has_brim() == brim);
    if (brim)
        REQUIRE(print.objects().front()->firstLayerObjectBrimBoundingBox.defined);

    float single_area = 0.f, single_height = 0.f;
    std::string single_name;
    const BoundingBox single_bbox = print.get_object(0)->get_first_layer_bbox(single_area, single_height, single_name);
    REQUIRE(single_bbox.defined);
    REQUIRE(single_area > 0.f);

    // Keep the original instance away from all four extrema of the final bounding box.
    const Vec3d origin = object->instances.front()->get_offset();
    for (const Vec3d &offset : {Vec3d(-45., 0., 0.), Vec3d(45., 50., 0.), Vec3d(0., -50., 0.)})
        object->add_instance(*object->instances.front())->set_offset(origin + offset);
    print.apply(model, config);
    print.process();

    REQUIRE(print.objects().size() == 1);
    PrintObject *print_object = print.get_object(0);
    REQUIRE(print_object->instances().size() == 4);
    if (brim)
        REQUIRE(print_object->firstLayerObjectBrimBoundingBox.defined);
    float area = 0.f, height = 0.f;
    std::string name;
    const BoundingBox bbox = print_object->get_first_layer_bbox(area, height, name);
    REQUIRE(bbox.defined);

    // The copies extend the single-instance bounds by their known XY offsets.
    CHECK(std::abs(bbox.min.x() - single_bbox.min.x() + scaled(45.)) <= scaled(0.01));
    CHECK(std::abs(bbox.max.x() - single_bbox.max.x() - scaled(45.)) <= scaled(0.01));
    CHECK(std::abs(bbox.min.y() - single_bbox.min.y() + scaled(50.)) <= scaled(0.01));
    CHECK(std::abs(bbox.max.y() - single_bbox.max.y() - scaled(50.)) <= scaled(0.01));
    CHECK_THAT(area, Catch::Matchers::WithinRel(single_area, 1e-6f));
    CHECK_THAT(height, Catch::Matchers::WithinAbs(single_height, 1e-6));
    CHECK(name == single_name);
}

SCENARIO("PrintObject: object layer heights", "[PrintObject]") {
    GIVEN("20mm cube and default initial config, initial layer height of 2mm") {
        WHEN("generate_object_layers() is called for 2mm layer heights and nozzle diameter of 3mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "initial_layer_print_height", 2 },
				{ "layer_height", 		2 },
	            { "nozzle_diameter", 	3 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
            THEN("The output vector has 10 entries") {
                REQUIRE(layers.size() == 10);
            }
            AND_THEN("Each layer is approximately 2mm above the previous Z") {
                coordf_t last = 0.0;
                for (size_t i = 0; i < layers.size(); ++ i) {
                    REQUIRE((layers[i]->print_z - last) == Approx(2.0));
                    last = layers[i]->print_z;
                }
            }
        }
        WHEN("generate_object_layers() is called for 10mm layer heights and nozzle diameter of 11mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "initial_layer_print_height", 2 },
				{ "layer_height", 		10 },
	            { "nozzle_diameter", 	11 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
			THEN("The output vector has 3 entries") {
                REQUIRE(layers.size() == 3);
            }
            AND_THEN("Layer 0 is at 2mm") {
                REQUIRE(layers.front()->print_z == Approx(2.0));
            }
            AND_THEN("Layer 1 is at 12mm") {
                REQUIRE(layers[1]->print_z == Approx(12.0));
            }
        }
        WHEN("generate_object_layers() is called for 15mm layer heights and nozzle diameter of 16mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "initial_layer_print_height", 2 },
				{ "layer_height", 		15 },
	            { "nozzle_diameter", 	16 }
	        });
            ConstLayerPtrsAdaptor layers = print.objects().front()->layers();
			THEN("The output vector has 2 entries") {
                REQUIRE(layers.size() == 2);
            }
            AND_THEN("Layer 0 is at 2mm") {
                REQUIRE(layers[0]->print_z == Approx(2.0));
            }
            AND_THEN("Layer 1 is at 17mm") {
                REQUIRE(layers[1]->print_z == Approx(17.0));
            }
        }
#if 0
        WHEN("generate_object_layers() is called for 15mm layer heights and nozzle diameter of 5mm") {
            Slic3r::Print print;
            Slic3r::Test::init_and_process_print({TestMesh::cube_20x20x20}, print, {
        		{ "initial_layer_print_height", 2 },
				{ "layer_height", 		15 },
	            { "nozzle_diameter", 	5 }
	        });
			const std::vector<Slic3r::Layer*> &layers = print.objects().front()->layers();
			THEN("The layer height is limited to 5mm.") {
                CHECK(layers.size() == 5);
                coordf_t last = 2.0;
                for (size_t i = 1; i < layers.size(); i++) {
                    REQUIRE((layers[i]->print_z - last) == Approx(5.0));
                    last = layers[i]->print_z;
                }
            }
        }
#endif
    }
}

TEST_CASE("An object too thin for any layer fails with a slicing error", "[PrintObject][Regression]")
{
    const int  raft_layers      = GENERATE(0, 2);
    const bool precise_z_height = GENERATE(false, true);
    DYNAMIC_SECTION("raft_layers " << raft_layers << ", precise_z_height " << precise_z_height) {
        Slic3r::Print print;
        Slic3r::Model model;
        Slic3r::Test::init_print({make_cube(20, 20, 0.002)}, print, model, {
            { "layer_height",               0.2 },
            { "initial_layer_print_height", 0.2 },
            { "min_layer_height",           0.07 },
            { "raft_layers",                raft_layers },
            { "precise_z_height",           precise_z_height }
        });
        REQUIRE_THROWS_WITH(print.process(), Catch::Matchers::Contains("No layers were detected"));
    }
}

static TriangleMesh internal_bridge_step()
{
    // Orca: The smaller tower leaves a shoulder whose solid skin needs internal bridges
    // over the sparse infill in the base, without relying on an external model file.
    TriangleMesh mesh = make_cube(30, 24, 3);
    TriangleMesh tower = make_cube(14, 10, 1);
    tower.translate(8, 7, 3);
    mesh.merge(tower);
    return mesh;
}

static DynamicPrintConfig internal_bridge_config(const std::string &pattern)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "15%"},
                                   {"infill_direction", 45},
                                   {"internal_bridge_angle", 0},
                                   {"thick_internal_bridges", true},
                                   {"top_shell_layers", 3},
                                   {"bottom_shell_layers", 2},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    return config;
}

TEST_CASE("Internal bridge angles follow the lower infill layer and model rotation", "[PrintObject][InternalBridge][Regression]")
{
    const std::string pattern = GENERATE("hilbertcurve", "octagramspiral");
    const double rotation = GENERATE(23., -123.);
    const std::vector<double> cycle{10., 30., 70.};
    auto config = internal_bridge_config(pattern);
    config.set_deserialize_strict({{"sparse_infill_rotate_template", "10,30,70"},
                                   {"align_infill_direction_to_model", true}});
    Print print;
    Model model;
    init_print({internal_bridge_step()}, print, model, config, false);
    model.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., Geometry::deg2rad(rotation)));
    print.apply(model, config);
    print.process();
    const PrintObject &object = *print.objects().front();
    size_t bridges = 0;
    for (size_t i = 1; i < object.layer_count(); ++i) {
        // Orca: The support is one layer below the bridge. Check the template and model
        // rotation together, including normalization when the resulting angle is negative.
        double expected = std::fmod(cycle[(i - 1) % cycle.size()] + 90. + rotation, 180.);
        if (expected < 0.) expected += 180.;
        for (const LayerRegion *region : object.get_layer(i)->regions())
            for (const Surface *surface : region->fill_surfaces.filter_by_type(stInternalBridge)) {
                CAPTURE(pattern, rotation, i);
                CHECK_THAT(Geometry::rad2deg(surface->bridge_angle), Catch::Matchers::WithinAbs(expected, 0.001));
                ++bridges;
            }
    }
    REQUIRE(bridges > 0);
}

TEST_CASE("Turning infill does not replace the anchors of another region", "[PrintObject][InternalBridge][Regression]")
{
    // Orca: Keep the right-hand region fixed while changing the left-hand pattern in the
    // same object. Its bridge areas must be independent of a previous candidate's anchors.
    auto right_bridges = [](const std::string &left_pattern) {
        auto config = internal_bridge_config(left_pattern);
        Print print;
        Model model;
        init_print({internal_bridge_step()}, print, model, config, false);
        TriangleMesh right = internal_bridge_step();
        right.translate(50, 0, 0);
        ModelVolume *volume = model.objects.front()->add_volume(std::move(right));
        volume->config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipRectilinear));
        volume->config.set_key_value("infill_direction", new ConfigOptionFloat(17.));
        print.apply(model, config);
        print.process();
        std::map<size_t, Polygons> result;
        const PrintObject &object = *print.objects().front();
        for (size_t i = 0; i < object.layer_count(); ++i)
            for (const LayerRegion *region : object.get_layer(i)->regions())
                if (region->region().config().infill_direction == 17.)
                    polygons_append(result[i], to_polygons(region->fill_surfaces.filter_by_type(stInternalBridge)));
        return result;
    };
    const auto baseline = right_bridges("rectilinear");
    const auto actual = right_bridges(GENERATE("hilbertcurve", "octagramspiral"));
    REQUIRE(actual.size() == baseline.size());
    double total_area = 0.;
    for (const auto &[layer, expected] : baseline) {
        CAPTURE(layer);
        const auto &polys = actual.at(layer);
        CHECK(area(diff(expected, polys)) < scaled<double>(1.) * scaled<double>(1.) * 1e-6);
        CHECK(area(diff(polys, expected)) < scaled<double>(1.) * scaled<double>(1.) * 1e-6);
        total_area += area(expected);
    }
    REQUIRE(total_area > 0.);
}

namespace {

const double tab_top_z = 5.0;
const double narrow_wall = 1.186;

Print &tube_with_tab(Print &print, Model &model, const DynamicPrintConfig &config)
{
    ModelObject *object = model.add_object();
    object->name = "tube_with_tab.stl";
    object->add_volume(make_cube(20., 30., 10.), ModelVolumeType::MODEL_PART, false);
    TriangleMesh tab = make_cube(20., 8.5, 5.);
    tab.translate(0.f, -8.f, 0.f);
    object->add_volume(std::move(tab), ModelVolumeType::MODEL_PART, false);
    TriangleMesh bore = make_cube(20. - 2. * narrow_wall, 30. - 2. * narrow_wall, 12.);
    bore.translate(float(narrow_wall), float(narrow_wall), -1.f);
    object->add_volume(std::move(bore), ModelVolumeType::NEGATIVE_VOLUME, false);
    object->add_instance();
    object->ensure_on_bed();

    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return print;
}

DynamicPrintConfig narrow_wall_config(bool only_one_wall_top, double top_surface_expansion)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "wall_generator",        "arachne" },
        { "wall_loops",            2 },
        { "nozzle_diameter",       "0.4" },
        { "line_width",            0.42 },
        { "outer_wall_line_width", 0.42 },
        { "inner_wall_line_width", 0.45 },
        { "min_bead_width",        "85%" },
        { "precise_outer_wall",    true },
        { "wall_sequence",         "inner wall/outer wall" },
        { "only_one_wall_top",     only_one_wall_top },
        { "top_surface_expansion", top_surface_expansion },
    });
    return config;
}

double perimeter_length_at(const Print &print, double print_z)
{
    for (const Layer *layer : print.objects().front()->layers()) {
        if (std::abs(layer->print_z - print_z) > EPSILON)
            continue;
        double length = 0.;
        for (const LayerRegion *region : layer->regions()) {
            const ExtrusionEntityCollection walls = region->perimeters.flatten();
            for (const ExtrusionEntity *entity : walls.entities)
                length += unscaled<double>(entity->length());
        }
        return length;
    }
    return 0.;
}

double far_wall_inner_wall_length(const Print &print, double print_z)
{
    for (const Layer *layer : print.objects().front()->layers()) {
        if (std::abs(layer->print_z - print_z) > EPSILON)
            continue;
        BoundingBox band = get_extents(layer->lslices);
        band.min.y()     = band.max.y() - scaled<coord_t>(3.);

        Polylines inner_walls;
        auto      collect = [&inner_walls](const ExtrusionPaths &paths) {
            for (const ExtrusionPath &path : paths)
                if (path.role() == erPerimeter)
                    inner_walls.emplace_back(path.as_polyline());
        };
        for (const LayerRegion *region : layer->regions()) {
            const ExtrusionEntityCollection walls = region->perimeters.flatten();
            for (const ExtrusionEntity *entity : walls.entities) {
                if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity))
                    collect(loop->paths);
                else if (const auto *multi_path = dynamic_cast<const ExtrusionMultiPath*>(entity))
                    collect(multi_path->paths);
                else if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity))
                    collect({ *path });
            }
        }
        return unscaled<double>(total_length(intersection_pl(inner_walls, band.polygon())));
    }
    return 0.;
}

} // namespace

// Ported from OrcaSlicer #17680 (ab5b55278b). Edge has no multifilament_config harness, so the two
// filaments are set up by hand.
TEST_CASE("Internal bridges stay out of the area of another filament", "[PrintObject][InternalBridge][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.set_deserialize_strict({{"enable_prime_tower", false},
                                   {"sparse_infill_pattern", "rectilinear"},
                                   {"sparse_infill_density", "15%"},
                                   {"internal_bridge_angle", 0},
                                   {"top_shell_layers", 3},
                                   {"bottom_shell_layers", 2},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    Print print;
    Model model;
    init_print({internal_bridge_step()}, print, model, config, false);
    // The infill of the right half prints in filament 2, so the shoulder's bridges meet at x = 15.
    // Both halves keep the walls of filament 1, so no wall separates their fill areas.
    TriangleMesh right_half = make_cube(16, 26, 6);
    right_half.translate(15, -1, -1);
    ModelVolume *right = model.objects.front()->add_volume(std::move(right_half), ModelVolumeType::PARAMETER_MODIFIER, false);
    right->config.set_key_value("solid_infill_filament", new ConfigOptionInt(2));
    right->config.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
    print.apply(model, config);
    print.process();
    double bridge_area = 0.;
    double other_filament_area = 0.;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions()) {
            const Polygons bridges = to_polygons(region->fill_surfaces.filter_by_type(stInternalBridge));
            bridge_area += area(bridges);
            for (const LayerRegion *other : layer->regions())
                if (other->region().extruder(frSolidInfill) != region->region().extruder(frSolidInfill))
                    other_filament_area += area(intersection(bridges, to_polygons(other->fill_expolygons)));
        }
    const double square_mm = scaled<double>(1.) * scaled<double>(1.);
    REQUIRE(bridge_area > square_mm);
    // Edge: a sliver one SCALED_EPSILON wide (about 0.001 mm2 here) stays along the border after the
    // bridges are applied; without the clip the bridges reach millimetres into the other filament.
    CHECK(other_filament_area < square_mm * 0.01);
}

// Ported from OrcaSlicer #18753. Edge's internal_bridge_config takes only the pattern.
TEST_CASE("A narrow hollow beam is bridged when small internal bridges are not filtered", "[PrintObject][InternalBridge][Regression]")
{
    // Three walls leave a cavity about 2.5 mm wide in a 5 mm beam: under the six bridge lines (2.7 mm) that the
    // default filter asks for, over the two lines needed without filtering.
    const std::string filter = GENERATE("disabled", "nofilter");
    CAPTURE(filter);
    auto config = internal_bridge_config("grid");
    config.set_deserialize_strict({{"dont_filter_internal_bridges", filter},
                                   {"sparse_infill_density", "0%"},
                                   {"wall_generator", "classic"},
                                   {"wall_loops", 3},
                                   {"nozzle_diameter", "0.4"},
                                   {"outer_wall_line_width", 0.45},
                                   {"inner_wall_line_width", 0.45},
                                   {"internal_solid_infill_line_width", 0.45},
                                   {"bridge_flow", 1},
                                   {"internal_bridge_flow", 1},
                                   {"infill_wall_overlap", "0%"},
                                   {"ensure_vertical_shell_thickness", "none"}});
    Print print;
    init_and_process_print({make_cube(40., 5., 3.)}, print, config);
    const PrintObject &object = *print.objects().front();
    // The first of the three top shell layers spans the cavity.
    const Layer *layer = object.get_layer(int(object.layer_count()) - 3);
    double cavity = 0., bridged = 0.;
    for (const LayerRegion *region : layer->lower_layer->regions())
        cavity += area(to_polygons(region->fill_expolygons));
    for (const LayerRegion *region : layer->regions())
        bridged += area(to_polygons(region->fill_surfaces.filter_by_type(stInternalBridge)));
    REQUIRE(cavity > 0.);
    if (filter == "disabled")
        CHECK(bridged == 0.);
    else
        CHECK(bridged > 0.9 * cavity);
}

TEST_CASE("Only one wall on top surfaces keeps the inner walls of narrow walls away from the top surface", "[PrintObject][Perimeters]")
{
    // Orca #14929 (OD2): 0 re-onions the region beside the top surface, 2 clips the inner walls over it.
    // Upstream's #16174 test runs both; #352 dropped the GENERATE as top_surface_expansion was not ported yet.
    const double top_surface_expansion = GENERATE(0.0, 2.0);
    CAPTURE(top_surface_expansion);

    struct TabTopLayer {
        double perimeters;
        double far_wall_inner_walls;
    };
    auto tab_top_layer_for = [top_surface_expansion](bool only_one_wall_top) {
        Print print;
        Model model;
        tube_with_tab(print, model, narrow_wall_config(only_one_wall_top, top_surface_expansion));
        print.process();
        REQUIRE_FALSE(print.objects().empty());
        return TabTopLayer{ perimeter_length_at(print, tab_top_z), far_wall_inner_wall_length(print, tab_top_z) };
    };

    const TabTopLayer plain    = tab_top_layer_for(false);
    const TabTopLayer one_wall = tab_top_layer_for(true);

    REQUIRE(plain.far_wall_inner_walls > 10.);
    CHECK(one_wall.perimeters < plain.perimeters);
    CHECK_THAT(one_wall.far_wall_inner_walls, Catch::Matchers::WithinAbs(plain.far_wall_inner_walls, 1.0));
}

// Orca #16177: a hole in an internal-bridge area is its own (CW) polygon. Filtering polygon-by-polygon
// dropped the hole when it did not touch internal_unsupported_area, so the next layer saw unsupported
// infill over the hole and stacked a second internal bridge. Filtering whole ExPolygons keeps the hole.
TEST_CASE("Internal bridge areas keep holes so they are not re-bridged on the next layer", "[PrintObject][InternalBridge]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_density", "15%"},
                                   {"thick_internal_bridges", true},
                                   {"top_shell_layers", 3},
                                   {"bottom_shell_layers", 2},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    Print print;
    Model model;
    init_print({TestMesh::cube_with_hole}, print, model, config, false);
    print.process();
    REQUIRE_FALSE(print.objects().empty());
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.layer_count() > 2);

    const double max_overlap = scaled<double>(1.) * scaled<double>(1.) * 1e-3;
    for (size_t i = 0; i + 1 < object.layer_count(); ++i) {
        Polygons this_bridge;
        Polygons next_bridge;
        for (const LayerRegion *region : object.get_layer(i)->regions())
            polygons_append(this_bridge, to_polygons(region->fill_surfaces.filter_by_type(stInternalBridge)));
        for (const LayerRegion *region : object.get_layer(i + 1)->regions())
            polygons_append(next_bridge, to_polygons(region->fill_surfaces.filter_by_type(stInternalBridge)));
        if (this_bridge.empty() || next_bridge.empty())
            continue;
        CAPTURE(i);
        CHECK(area(intersection(this_bridge, next_bridge)) < max_overlap);
    }
}

// Orca #16570: sloping walls shift adjacent infill contours so the solid anchor strip can
// collapse below a printable width. Edge has no Spiral Inset pattern, so that GENERATE key from
// upstream is dropped. (relative_bridge_angle came with the OrcaSlicer #12055 port.)
TEST_CASE("Internal bridge ends have support along sloping infill boundaries", "[PrintObject][InternalBridge][Regression]")
{
    const std::string solid_pattern  = GENERATE("rectilinear", "concentric");
    const std::string wall_generator = GENERATE("classic", "arachne");
    const std::string overlap        = GENERATE("-55%", "15%");
    const double      taper          = GENERATE(0., 0.1);
    CAPTURE(solid_pattern, wall_generator, overlap, taper);
    auto config = internal_bridge_config("hilbertcurve");
    config.set_deserialize_strict({{"infill_wall_overlap", overlap},
                                   {"internal_solid_infill_pattern", solid_pattern},
                                   {"wall_generator", wall_generator},
                                   {"internal_solid_infill_line_width", 0.22},
                                   {"sparse_infill_line_width", 0.23},
                                   {"wall_loops", 3},
                                   {"internal_bridge_angle", 90},
                                   {"relative_bridge_angle", false},
                                   {"layer_height", 0.02},
                                   {"initial_layer_print_height", 0.1},
                                   {"nozzle_diameter", 0.2},
                                   {"top_shell_layers", 10},
                                   {"detect_narrow_internal_solid_infill", false},
                                   {"ensure_vertical_shell_thickness", "none"},
                                   {"only_one_wall_top", false}});
    TriangleMesh mesh = make_cylinder(15., 3.);
    for (Vec3f &vertex : mesh.its.vertices) {
        const float factor = 1.f - float(taper) * vertex.z() / 3.f;
        vertex.x() *= factor;
        vertex.y() *= factor;
    }
    Print print;
    Model model;
    init_print({mesh}, print, model, config, false);
    print.process();
    const PrintObject &object = *print.objects().front();
    size_t checked = 0;
    for (size_t i = 1; i < object.layer_count(); ++i) {
        const auto &regions = object.get_layer(i)->regions();
        if (std::none_of(regions.begin(), regions.end(), [](const LayerRegion *region) {
                return !region->fill_surfaces.filter_by_type(stInternalBridge).empty();
            }))
            continue;
        Polygons support;
        for (const LayerRegion *region : object.get_layer(i - 1)->regions()) {
            region->perimeters.polygons_covered_by_width(support, 0.f);
            region->fills.polygons_covered_by_width(support, 0.f);
        }
        REQUIRE_FALSE(support.empty());
        const AABBTreeLines::LinesDistancer<Line> support_tree(to_lines(union_(support)));
        for (const LayerRegion *region : object.get_layer(i)->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities) {
                if (entity->role() != erInternalBridgeInfill)
                    continue;
                const auto *path = dynamic_cast<const ExtrusionPath *>(entity);
                REQUIRE(path != nullptr);
                // Edge's ExtrusionPath::polyline is already a Polyline (upstream wraps it).
                for (const Line &line : path->polyline.lines()) {
                    if (line.length() < scale_(3. * path->width))
                        continue;
                    for (const Point &point : {line.a, line.b}) {
                        CAPTURE(i, point.x(), point.y());
                        const double gap = unscale<double>(support_tree.distance_from_lines<true>(point)) - 0.5 * path->width;
                        CHECK(gap <= 0.01);
                        ++checked;
                    }
                }
            }
    }
    REQUIRE(checked > 0);
}

// Orca #16461: a PrintObject groups copies that share their transformation but the XY shift.
// Contouring used to skip (or, upstream, throw) when the ModelObject had more than one instance.

static void place_two_cube_instances_apart(Print &print, Model &model)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "zaa_enabled", "1" } });
    ModelObject *object = model.add_object();
    object->add_volume(make_cube(20., 20., 20.));
    object->add_instance()->set_offset(Vec3d(50., 100., 0.));
    object->add_instance()->set_offset(Vec3d(80., 100., 0.));
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
}

TEST_CASE("Z contouring slices an object that has several instances", "[PrintObject]")
{
    Print print;
    Model model;
    place_two_cube_instances_apart(print, model);
    REQUIRE(print.objects().size() == 1);
    REQUIRE(print.objects().front()->instances().size() == 2);

    CHECK_NOTHROW(print.process());
    CHECK(print.objects().front()->is_step_done(posContouring));
}

TEST_CASE("Z contouring slices instances of one object that are turned differently", "[PrintObject]")
{
    Print print;
    Model model;
    place_two_cube_instances_apart(print, model);
    model.objects.front()->instances.back()->set_rotation(Z, PI / 4.);
    print.apply(model, DynamicPrintConfig(print.full_print_config()));
    REQUIRE(print.objects().size() == 2);

    CHECK_NOTHROW(print.process());
    for (const PrintObject *object : print.objects())
        CHECK(object->is_step_done(posContouring));
}

static void slice_tilted_box_instances(const std::vector<double> &z_rotations, Print &print, Model &model)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "zaa_enabled", "1" } });

    TriangleMesh box = make_cube(20., 20., 10.);
    box.rotate_x(float(PI / 12.));
    ModelObject *object = model.add_object();
    object->add_volume(std::move(box));
    for (size_t idx = 0; idx < z_rotations.size(); ++idx) {
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(50. + 50. * double(idx), 100., 0.));
        instance->set_rotation(Z, z_rotations[idx]);
    }
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    print.process();
}

// Z delta contouring stored on each extrusion point, keyed by XY in the PrintObject frame.
static std::vector<std::map<std::pair<coord_t, coord_t>, float>> contoured_heights(const PrintObject &object)
{
    std::vector<std::map<std::pair<coord_t, coord_t>, float>> heights(object.layer_count());
    for (size_t layer_idx = 0; layer_idx < object.layer_count(); ++layer_idx) {
        auto &layer_heights = heights[layer_idx];
        std::function<void(const ExtrusionEntity &)> visit = [&](const ExtrusionEntity &entity) {
            if (const auto *path = dynamic_cast<const ExtrusionPath *>(&entity)) {
                if (path->z_contoured())
                    for (const Point &pt : path->polyline.points)
                        layer_heights[{ pt.x(), pt.y() }] = path->z_contour->z_at(pt);
            } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(&entity)) {
                for (const ExtrusionPath &path : multipath->paths)
                    visit(path);
            } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(&entity)) {
                for (const ExtrusionPath &path : loop->paths)
                    visit(path);
            } else if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(&entity)) {
                for (const ExtrusionEntity *child : collection->entities)
                    visit(*child);
            }
        };
        for (const LayerRegion *region : object.get_layer(int(layer_idx))->regions()) {
            visit(region->perimeters);
            visit(region->fills);
        }
    }
    return heights;
}

TEST_CASE("Z contouring follows the surface of each instance as it is turned", "[PrintObject]")
{
    Print print;
    Model model;
    slice_tilted_box_instances({ 0., PI / 2. }, print, model);
    REQUIRE(print.objects().size() == 2);

    for (const PrintObject *object : print.objects()) {
        const double z_rotation = object->instances().front().model_instance->get_rotation().z();
        Print reference;
        Model reference_model;
        slice_tilted_box_instances({ z_rotation }, reference, reference_model);
        REQUIRE(reference.objects().size() == 1);

        const auto heights           = contoured_heights(*object);
        const auto reference_heights = contoured_heights(*reference.objects().front());
        REQUIRE(heights.size() == reference_heights.size());

        size_t matched = 0, lifted = 0;
        for (size_t layer_idx = 0; layer_idx < heights.size(); ++layer_idx) {
            for (const auto &[xy, z] : heights[layer_idx]) {
                const auto it = reference_heights[layer_idx].find(xy);
                if (it == reference_heights[layer_idx].end())
                    continue;
                INFO("layer " << layer_idx << ", rotation " << z_rotation);
                CHECK(std::abs(z - it->second) <= 0.001f);
                ++matched;
                if (std::abs(z) > 0.01f)
                    ++lifted;
            }
        }
        INFO("rotation " << z_rotation);
        CHECK(matched > 100);
        CHECK(lifted > 0);
    }
}

// Per-object Auto-Drop (D5, section 3): contouring takes the ground from the object's lowest point
// (PrintObject::contour_z), so an object lifted off the bed with Auto-Drop off is contoured as it is on the bed,
// shifted up by the gap.
static void slice_tilted_box_lifted(double lift, Print &print, Model &model)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "zaa_enabled", "1" }, { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" } });

    TriangleMesh box = make_cube(20., 20., 10.);
    box.rotate_x(float(PI / 12.));
    ModelObject *object = model.add_object();
    object->add_volume(std::move(box));
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    object->translate_instances(Vec3d(0., 0., lift));
    object->auto_drop = lift == 0.;
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    // Supports off: a lifted object stops at the empty first layer (psSkirtBrim), after contouring has run.
    try {
        print.process();
    } catch (const SlicingErrors &) {
    }
}

TEST_CASE("Z contouring of an object floating above the bed matches the same object on the bed", "[PrintObject][FloatingObject]")
{
    Print on_bed, floating;
    Model on_bed_model, floating_model;
    slice_tilted_box_lifted(0., on_bed, on_bed_model);
    slice_tilted_box_lifted(5., floating, floating_model);
    REQUIRE(on_bed.objects().size() == 1);
    REQUIRE(floating.objects().size() == 1);
    REQUIRE(floating.objects().front()->is_step_done(posContouring));

    const auto   reference = contoured_heights(*on_bed.objects().front());
    const auto   heights   = contoured_heights(*floating.objects().front());
    const size_t gap       = 25; // 5 mm of 0.2 mm layers
    REQUIRE(heights.size() == reference.size() + gap);
    for (size_t layer_idx = 0; layer_idx < gap; ++layer_idx)
        CHECK(heights[layer_idx].empty());

    // The slicing planes sit 5 mm higher in the mesh's float coordinates, so a contour point may land a few nanometres
    // away from its on-bed twin, and a layer may gain or lose one where a plane grazes an edge. Each reference point is
    // matched to the nearest point within 2 um of it on the same layer; its height must agree.
    const coord_t tol     = coord_t(scale_(0.002));
    size_t        matched = 0, lifted = 0, total = 0;
    for (size_t layer_idx = 0; layer_idx < reference.size(); ++layer_idx) {
        const auto &layer = heights[layer_idx + gap];
        total += reference[layer_idx].size();
        for (const auto &[xy, z] : reference[layer_idx]) {
            const float *found = nullptr;
            double       best  = std::numeric_limits<double>::max();
            for (auto it = layer.lower_bound({ xy.first - tol, std::numeric_limits<coord_t>::lowest() });
                 it != layer.end() && it->first.first <= xy.first + tol; ++it) {
                const double dx = double(it->first.first - xy.first), dy = double(it->first.second - xy.second);
                if (std::abs(dy) <= double(tol) && dx * dx + dy * dy < best) {
                    best  = dx * dx + dy * dy;
                    found = &it->second;
                }
            }
            if (found == nullptr)
                continue;
            INFO("layer " << layer_idx);
            CHECK(std::abs(z - *found) <= 0.001f);
            ++matched;
            if (std::abs(z) > 0.01f)
                ++lifted;
        }
    }
    INFO("matched " << matched << " of " << total);
    CHECK(matched > 100);
    CHECK(matched * 100 >= total * 95);
    CHECK(lifted > 0);
}

// A raft lifts print_z but neither the slicing planes nor the mesh the rays are cast in. Contouring used to take the
// raft for a gap under the surface: flat tops on a raft were not contoured, and leaning walls could be lowered.
static void slice_contoured(const TriangleMesh &mesh, const std::string &raft_layers, const std::string &raft_gap, Print &print, Model &model)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "zaa_enabled", "1" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "independent_support_layer_height", "1" }, // or the gap is rounded to whole layers
        { "raft_layers", raft_layers },
        { "raft_contact_distance", raft_gap },
        // The raft layers count when the solid infill alternates its direction; here it keeps one direction.
        { "solid_infill_rotate_template", "45" },
    });
    ModelObject *object = model.add_object();
    object->add_volume(mesh);
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.set_status_silent();
    print.process();
}

TEST_CASE("Z contouring of an object on a raft matches the same object without the raft", "[PrintObject][Raft][Regression]")
{
    // A top surface that slopes 5 degrees, and walls that lean inwards, 25 and 12 degrees from vertical.
    struct Shape { const char *name; double tilt; double top_inset; };
    const Shape shape = GENERATE(Shape{ "sloping top", 5., 0. }, Shape{ "walls leaning 25 degrees", 0., 2.8 }, Shape{ "walls leaning 12 degrees", 0., 1.3 });
    CAPTURE(shape.name);
    indexed_triangle_set its = its_make_cube(20., 20., 6.);
    for (stl_vertex &v : its.vertices)
        if (v.z() > 3.f) {
            v.x() += float(v.x() > 10.f ? -shape.top_inset : shape.top_inset);
            v.y() += float(v.y() > 10.f ? -shape.top_inset : shape.top_inset);
        }
    TriangleMesh mesh(std::move(its));
    if (shape.tilt > 0.)
        mesh.rotate_x(float(Geometry::deg2rad(shape.tilt)));

    Print reference_print;
    Model reference_model;
    slice_contoured(mesh, "0", "0.1", reference_print, reference_model);
    const auto reference = contoured_heights(*reference_print.objects().front());

    auto count_moved = [](const auto &heights) {
        size_t n = 0;
        for (const auto &layer : heights)
            for (const auto &[xy, z] : layer)
                n += std::abs(z) > 0.01f;
        return n;
    };
    const size_t reference_moved = count_moved(reference);
    if (shape.tilt > 0.)
        REQUIRE(reference_moved > 1000);
    else
        REQUIRE(reference_moved == 0);

    for (const char *raft_layers : { "1", "2", "4" })
        for (const char *raft_gap : { "0", "0.1", "0.25" }) {
            CAPTURE(raft_layers, raft_gap);
            Print print;
            Model model;
            slice_contoured(mesh, raft_layers, raft_gap, print, model);
            const PrintObject &object = *print.objects().front();
            REQUIRE(object.slicing_parameters().object_print_z_min > 0.19);
            const auto heights = contoured_heights(object);
            REQUIRE(heights.size() == reference.size());

            size_t matched = 0, total = 0, wrong = 0;
            for (size_t layer_idx = 0; layer_idx < heights.size(); ++layer_idx) {
                total += reference[layer_idx].size();
                for (const auto &[xy, z] : reference[layer_idx])
                    if (const auto it = heights[layer_idx].find(xy); it != heights[layer_idx].end()) {
                        ++matched;
                        wrong += std::abs(z - it->second) > 0.001f;
                    }
            }
            CHECK(wrong == 0);
            CHECK(matched * 100 >= total * 95);
            CHECK(double(count_moved(heights)) == Approx(double(reference_moved)).epsilon(0.02));
        }
}

// OD2 review: options read by prepare_infill() (bridge_over_infill(), the separated-infill bodies) must
// invalidate posPrepareInfill, or changing them after a first slice changes nothing in the GUI. Not crossing
// zero, top_surface_density keeps the perimeters.
TEST_CASE("Changing a fill-preparation option re-runs the infill preparation", "[PrintObject][Invalidation]")
{
    struct Change { const char *key; const char *from; const char *to; };
    const std::vector<Change> changes{
        { "top_surface_density", "100%", "50%" },
        { "separated_infills", "0", "1" },
        { "center_of_surface_pattern", "each_surface", "each_model" },
    };
    for (const Change &change : changes) {
        CAPTURE(change.key);
        Print              print;
        Model              model;
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({ { change.key, change.from } });
        init_print({ TestMesh::cube_20x20x20 }, print, model, config);
        print.process();
        REQUIRE(print.is_step_done(posPrepareInfill));
        REQUIRE(print.is_step_done(posInfill));

        config.set_deserialize_strict({ { change.key, change.to } });
        CHECK(print.apply(model, config) == PrintBase::APPLY_STATUS_INVALIDATED);
        CHECK_FALSE(print.is_step_done(posPrepareInfill));
        CHECK_FALSE(print.is_step_done(posInfill));
        CHECK(print.is_step_done(posPerimeters));
    }
}

// Ported from OrcaSlicer #18136. Painting splits regions from the uncompensated slices, so XY
// compensation is dropped only when segmentation actually moves geometry.
static double sliced_area_mm2(const PrintObject &object)
{
    double total = 0.;
    for (const Layer *layer : object.layers()) {
        Polygons polygons;
        for (const LayerRegion *region : layer->regions())
            polygons_append(polygons, to_polygons(region->slices.surfaces));
        for (const ExPolygon &expolygon : union_ex(polygons))
            total += expolygon.area() * SCALING_FACTOR * SCALING_FACTOR;
    }
    return total;
}

struct FuzzySkinSlice
{
    double area_mm2 { 0. };
    size_t printing_regions { 0 };
    bool   warned_about_compensation { false };
};

static FuzzySkinSlice fuzzy_skin_slice(const PrintObject &object)
{
    FuzzySkinSlice result;
    result.area_mm2         = sliced_area_mm2(object);
    result.printing_regions = object.num_printing_regions();
    for (const PrintStateBase::Warning &warning : object.step_state_with_warnings(posSlice).warnings)
        if (warning.message.find("fuzzy skin painted") != std::string::npos)
            result.warned_about_compensation = true;
    return result;
}

static FuzzySkinSlice slice_cube_with_hole(bool paint_fuzzy_skin, const char *fuzzy_skin, double xy_hole_compensation)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "fuzzy_skin",                 fuzzy_skin },
        { "xy_hole_compensation",       xy_hole_compensation },
    });

    Print print;
    Model model;
    init_print({ TestMesh::cube_with_hole }, print, model, config);

    if (paint_fuzzy_skin) {
        ModelVolume &volume = *model.objects.front()->volumes.front();
        TriangleSelector selector(volume.mesh());
        for (int facet = 0; facet < int(volume.mesh().facets_count()); ++ facet)
            selector.set_facet(facet, EnforcerBlockerType::FUZZY_SKIN);
        REQUIRE(volume.fuzzy_skin_facets.set(selector));
        print.apply(model, config);
    }

    print.process();
    REQUIRE(print.objects().size() == 1);
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.is_fuzzy_skin_painted() == paint_fuzzy_skin);
    return fuzzy_skin_slice(object);
}

static FuzzySkinSlice slice_two_parts_one_painted(double xy_hole_compensation)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "fuzzy_skin",                 "none" },
        { "xy_hole_compensation",       xy_hole_compensation },
    });

    Print  print;
    Model  model;
    // Both volumes have to be on the object before the first apply, or the second one never slices.
    ModelObject &model_object = *model.add_object();
    model_object.name         = "two_parts.stl";

    TriangleMesh        holed      = mesh(TestMesh::cube_with_hole);
    const BoundingBoxf3 holed_part = holed.bounding_box();
    model_object.add_volume(std::move(holed));

    // Separate the two parts so the paint on one covers none of the other.
    TriangleMesh beside = make_cube(5., 5., 5.);
    beside.translate(float(holed_part.max.x() + 2.), float(holed_part.min.y()), float(holed_part.min.z()));
    ModelVolume &painted = *model_object.add_volume(std::move(beside));

    DynamicPrintConfig disabled_fuzzy_skin;
    disabled_fuzzy_skin.set_deserialize_strict("fuzzy_skin", "disabled_fuzzy");
    painted.config.apply(disabled_fuzzy_skin);

    TriangleSelector selector(painted.mesh());
    for (int facet = 0; facet < int(painted.mesh().facets_count()); ++ facet)
        selector.set_facet(facet, EnforcerBlockerType::FUZZY_SKIN);
    REQUIRE(painted.fuzzy_skin_facets.set(selector));

    model_object.add_instance();
    model_object.ensure_on_bed();
    print.auto_assign_extruders(&model_object);
    print.apply(model, config);
    print.set_status_silent();

    print.process();
    REQUIRE(print.objects().size() == 1);
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.is_fuzzy_skin_painted());
    return fuzzy_skin_slice(object);
}

TEST_CASE("Fuzzy skin painting drops XY size compensation", "[PrintObject][FuzzySkin][Regression]")
{
    // Enough to change the 10x10mm hole's area by far more than the margins checked below.
    const double hole_compensation = 0.3;
    // "none" is Painted only, where painting is the only source of fuzzy skin, and "all" is
    // Contour and hole, which is what painting forces a region to.
    const char *painted_only     = "none";
    const char *contour_and_hole = "all";

    // Painting applies, so the compensation is dropped.
    const FuzzySkinSlice painted_uncompensated = slice_cube_with_hole(true, painted_only, 0.);
    const FuzzySkinSlice painted_compensated   = slice_cube_with_hole(true, painted_only, hole_compensation);
    CHECK(painted_compensated.printing_regions == 2);
    CHECK_THAT(painted_compensated.area_mm2, Catch::Matchers::WithinRel(painted_uncompensated.area_mm2, 1e-9));
    CHECK(painted_compensated.warned_about_compensation);

    // An unpainted object still gets the compensation, which widens the hole.
    const FuzzySkinSlice plain_uncompensated = slice_cube_with_hole(false, painted_only, 0.);
    const FuzzySkinSlice plain_compensated   = slice_cube_with_hole(false, painted_only, hole_compensation);
    CHECK(plain_compensated.printing_regions == 1);
    CHECK(plain_compensated.area_mm2 < plain_uncompensated.area_mm2 - 1.);
    CHECK_FALSE(plain_compensated.warned_about_compensation);

    // Fuzzy skin set to Disabled prints no fuzzy skin, so the compensation still applies.
    const FuzzySkinSlice disabled_uncompensated = slice_cube_with_hole(true, "disabled_fuzzy", 0.);
    const FuzzySkinSlice disabled_compensated   = slice_cube_with_hole(true, "disabled_fuzzy", hole_compensation);
    CHECK(disabled_compensated.printing_regions == 1);
    CHECK(disabled_compensated.area_mm2 < disabled_uncompensated.area_mm2 - 1.);
    CHECK_FALSE(disabled_compensated.warned_about_compensation);

    // A parent already set to what painting forces splits nothing off, so the compensation still applies.
    const FuzzySkinSlice all_uncompensated = slice_cube_with_hole(true, contour_and_hole, 0.);
    const FuzzySkinSlice all_compensated   = slice_cube_with_hole(true, contour_and_hole, hole_compensation);
    CHECK(all_compensated.printing_regions == 1);
    CHECK(all_compensated.area_mm2 < all_uncompensated.area_mm2 - 1.);
    CHECK_FALSE(all_compensated.warned_about_compensation);

    // The unpainted part's painting region differs from its parent although nothing is painted on
    // it, so the compensation still applies.
    const FuzzySkinSlice two_parts_uncompensated = slice_two_parts_one_painted(0.);
    const FuzzySkinSlice two_parts_compensated   = slice_two_parts_one_painted(hole_compensation);
    CHECK(two_parts_uncompensated.area_mm2 > plain_uncompensated.area_mm2);
    CHECK(two_parts_compensated.area_mm2 < two_parts_uncompensated.area_mm2 - 1.);
    CHECK_FALSE(two_parts_compensated.warned_about_compensation);
}

TEST_CASE("Infill combination with a raft survives a first object layer above the combination limit", "[PrintObject][Regression]")
{
    Print print;
    Model model;
    init_print({make_cube(20, 20, 5)}, print, model, {
        { "layer_height",                        0.25 },
        { "initial_layer_print_height",          0.25 },
        { "raft_layers",                         2 },
        { "nozzle_diameter",                     "0.4" },
        { "sparse_infill_density",               "15%" },
        { "infill_combination",                  true },
        { "infill_combination_max_layer_height", "50%" }
    });
    REQUIRE_NOTHROW(print.process());
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.layer_count() > 0);
    REQUIRE(object.get_layer(0)->id() == 2);
    // Every layer is taller than the 0.2 mm limit, so nothing may be combined.
    for (const Layer *layer : object.layers())
        for (const LayerRegion *layerm : layer->regions()) {
            CHECK(layerm->fill_surfaces.filter_by_type(stInternalVoid).empty());
            for (const Surface *surface : layerm->fill_surfaces.filter_by_type(stInternal))
                CHECK(surface->thickness_layers == 1);
        }
}
