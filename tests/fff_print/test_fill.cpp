#include <catch2/catch.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "libslic3r/AABBTreeLines.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Fill/Fill.hpp"
#include "libslic3r/Fill/FillGyroid.hpp"
#include "libslic3r/Fill/AdaptiveInfillField.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/IntersectionPoints.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/SVG.hpp"
#include "libslic3r/calib.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/VariableWidth.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

using namespace Slic3r;

bool test_if_solid_surface_filled(const ExPolygon& expolygon, double flow_spacing, double angle = 0, double density = 1.0);

TEST_CASE("Fill: Pattern Path Length", "[Fill]") {
    std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("rectilinear"));
    filler->angle = float(-(PI)/2.0);
	FillParams fill_params;
	filler->spacing = 5;
	fill_params.dont_adjust = true;
	//fill_params.endpoints_overlap = false;
	fill_params.density = float(filler->spacing / 50.0);

    auto test = [&filler, &fill_params] (const ExPolygon& poly) -> Slic3r::Polylines {
        Slic3r::Surface surface(stTop, poly);
        return filler->fill_surface(&surface, fill_params);
    };

    SECTION("Square") {
        Slic3r::Points test_set;
        test_set.reserve(4);
        std::vector<Vec2d> points {Vec2d(0,0), Vec2d(100,0), Vec2d(100,100), Vec2d(0,100)};
        for (size_t i = 0; i < 4; ++i) {
            std::transform(points.cbegin()+i, points.cend(),   std::back_inserter(test_set), [] (const Vec2d& a) -> Point { return Point::new_scale(a.x(), a.y()); } ); 
            std::transform(points.cbegin(), points.cbegin()+i, std::back_inserter(test_set), [] (const Vec2d& a) -> Point { return Point::new_scale(a.x(), a.y()); } );
            Slic3r::Polylines paths = test(Slic3r::ExPolygon(test_set));
            REQUIRE(paths.size() == 1); // one continuous path

            // TODO: determine what the "Expected length" should be for rectilinear fill of a 100x100 polygon. 
            // This check only checks that it's above scale(3*100 + 2*50) + scaled_epsilon.
            // ok abs($paths->[0]->length - scale(3*100 + 2*50)) - scaled_epsilon, 'path has expected length';
            REQUIRE(std::abs(paths[0].length() - static_cast<double>(scale_(3*100 + 2*50))) - SCALED_EPSILON > 0); // path has expected length

            test_set.clear();
        }
    }
    SECTION("Diamond with endpoints on grid") {
        std::vector<Vec2d> points {Vec2d(0,0), Vec2d(100,0), Vec2d(150,50), Vec2d(100,100), Vec2d(0,100), Vec2d(-50,50)};
        Slic3r::Points test_set;
        test_set.reserve(6);
        std::transform(points.cbegin(), points.cend(),   std::back_inserter(test_set), [] (const Vec2d& a) -> Point { return Point::new_scale(a.x(), a.y()); } );
        Slic3r::Polylines paths = test(Slic3r::ExPolygon(test_set));
        REQUIRE(paths.size() == 1); // one continuous path
    }

    SECTION("Square with hole") {
        std::vector<Vec2d> square {Vec2d(0,0), Vec2d(100,0), Vec2d(100,100), Vec2d(0,100)};
        std::vector<Vec2d> hole {Vec2d(25,25), Vec2d(75,25), Vec2d(75,75), Vec2d(25,75) };
        std::reverse(hole.begin(), hole.end());

        Slic3r::Points test_hole;
        Slic3r::Points test_square;

        std::transform(square.cbegin(), square.cend(), std::back_inserter(test_square), [] (const Vec2d& a) -> Point { return Point::new_scale(a.x(), a.y()); } );
        std::transform(hole.cbegin(), hole.cend(), std::back_inserter(test_hole), [] (const Vec2d& a) -> Point { return Point::new_scale(a.x(), a.y()); } );

        for (double angle : {-(PI/2.0), -(PI/4.0), -(PI), PI/2.0, PI}) {
            for (double spacing : {25.0, 5.0, 7.5, 8.5}) {
				fill_params.density = float(filler->spacing / spacing);
                filler->angle = float(angle);
                ExPolygon e(test_square, test_hole);
                Slic3r::Polylines paths = test(e);
#if 0
				{
					BoundingBox bbox = get_extents(e);
					SVG svg("c:\\data\\temp\\square_with_holes.svg", bbox);
					svg.draw(e);
					svg.draw(paths);
					svg.Close();
				}
#endif
                REQUIRE((paths.size() >= 1 && paths.size() <= 3));
                // paths don't cross hole
                REQUIRE(diff_pl(paths, offset(e, float(SCALED_EPSILON*10))).size() == 0);
            }
        }
    }
    SECTION("Regression: Missing infill segments in some rare circumstances") {
        filler->angle = float(PI/4.0);
		fill_params.dont_adjust = false;
        filler->spacing = 0.654498;
        //filler->endpoints_overlap = unscale(359974);
		fill_params.density = 1;
        filler->layer_id = 66;
        filler->z = 20.15;

        Slic3r::Points points {Point(25771516,14142125),Point(14142138,25771515),Point(2512749,14142131),Point(14142125,2512749)};
        Slic3r::Polylines paths = test(Slic3r::ExPolygon(points));
        REQUIRE(paths.size() == 1); // one continuous path

        // TODO: determine what the "Expected length" should be for rectilinear fill of a 100x100 polygon. 
        // This check only checks that it's above scale(3*100 + 2*50) + scaled_epsilon.
        // ok abs($paths->[0]->length - scale(3*100 + 2*50)) - scaled_epsilon, 'path has expected length';
        REQUIRE(std::abs(paths[0].length() - static_cast<double>(scale_(3*100 + 2*50))) - SCALED_EPSILON > 0); // path has expected length
    }

    SECTION("Rotated Square") {
        Slic3r::Points square { Point::new_scale(0,0), Point::new_scale(50,0), Point::new_scale(50,50), Point::new_scale(0,50)};
        Slic3r::ExPolygon expolygon(square);
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("rectilinear"));
		filler->bounding_box = get_extents(expolygon.contour);
        filler->angle = 0;
        
        Surface surface(stTop, expolygon);
        auto flow = Slic3r::Flow(0.69f, 0.4f, 0.50f);

		FillParams fill_params;
		fill_params.density = 1.0;
		filler->spacing = flow.spacing();

        for (auto angle : { 0.0, 45.0}) {
            surface.expolygon.rotate(angle, Point(0,0));
            Polylines paths = filler->fill_surface(&surface, fill_params);
            REQUIRE(paths.size() == 1);
        }
    }

    SECTION("Solid surface fill") {
        Slic3r::Points points {
                Slic3r::Point(59515297,5422499),Slic3r::Point(59531249,5578697),Slic3r::Point(59695801,6123186),
                Slic3r::Point(59965713,6630228),Slic3r::Point(60328214,7070685),Slic3r::Point(60773285,7434379),
                Slic3r::Point(61274561,7702115),Slic3r::Point(61819378,7866770),Slic3r::Point(62390306,7924789),
                Slic3r::Point(62958700,7866744),Slic3r::Point(63503012,7702244),Slic3r::Point(64007365,7434357),
                Slic3r::Point(64449960,7070398),Slic3r::Point(64809327,6634999),Slic3r::Point(65082143,6123325),
                Slic3r::Point(65245005,5584454),Slic3r::Point(65266967,5422499),Slic3r::Point(66267307,5422499),
                Slic3r::Point(66269190,8310081),Slic3r::Point(66275379,17810072),Slic3r::Point(66277259,20697500),
                Slic3r::Point(65267237,20697500),Slic3r::Point(65245004,20533538),Slic3r::Point(65082082,19994444),
                Slic3r::Point(64811462,19488579),Slic3r::Point(64450624,19048208),Slic3r::Point(64012101,18686514),
                Slic3r::Point(63503122,18415781),Slic3r::Point(62959151,18251378),Slic3r::Point(62453416,18198442),
                Slic3r::Point(62390147,18197355),Slic3r::Point(62200087,18200576),Slic3r::Point(61813519,18252990),
                Slic3r::Point(61274433,18415918),Slic3r::Point(60768598,18686517),Slic3r::Point(60327567,19047892),
                Slic3r::Point(59963609,19493297),Slic3r::Point(59695865,19994587),Slic3r::Point(59531222,20539379),
                Slic3r::Point(59515153,20697500),Slic3r::Point(58502480,20697500),Slic3r::Point(58502480,5422499)
        };
        Slic3r::ExPolygon expolygon(points);
         
        REQUIRE(test_if_solid_surface_filled(expolygon, 0.55) == true);
        REQUIRE(test_if_solid_surface_filled(expolygon, 0.55, PI/2.0) == true);
    }
    SECTION("Solid surface fill") {
        Slic3r::Points points {
            Point::new_scale(0,0),Point::new_scale(98,0),Point::new_scale(98,10), Point::new_scale(0,10)
        };
        Slic3r::ExPolygon expolygon(points);
         
        REQUIRE(test_if_solid_surface_filled(expolygon, 0.5, 45.0, 0.99) == true);
    }
}

bool test_if_solid_surface_filled(const ExPolygon& expolygon, double flow_spacing, double angle, double density)
{
    std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("rectilinear"));
	filler->bounding_box = get_extents(expolygon.contour);
    filler->angle = float(angle);

	Flow flow(float(flow_spacing), 0.4f, float(flow_spacing));
	filler->spacing = flow.spacing();

	FillParams fill_params;
	fill_params.density = float(density);
	fill_params.dont_adjust = false;

	Surface surface(stBottom, expolygon);
	Slic3r::Polylines paths = filler->fill_surface(&surface, fill_params);

    // check whether any part was left uncovered
    Polygons grown_paths;
    grown_paths.reserve(paths.size());

    // figure out what is actually going on here re: data types
    float line_offset = float(scale_(filler->spacing / 2.0 + EPSILON));
    std::for_each(paths.begin(), paths.end(), [line_offset, &grown_paths] (const Slic3r::Polyline& p) {
        polygons_append(grown_paths, offset(p, line_offset));
    });

	// Shrink the initial expolygon a bit, this simulates the infill / perimeter overlap that we usually apply.
    ExPolygons uncovered = diff_ex(offset(expolygon, - float(0.2 * scale_(flow_spacing))), grown_paths, ApplySafetyOffset::Yes);

    // ignore very small dots
    const double scaled_flow_spacing = std::pow(scale_(flow_spacing), 2);
    uncovered.erase(std::remove_if(uncovered.begin(), uncovered.end(), [scaled_flow_spacing](const ExPolygon& poly) { return poly.area() < scaled_flow_spacing; }), uncovered.end());

#if 0
	if (! uncovered.empty()) {
		BoundingBox bbox = get_extents(expolygon.contour);
		bbox.merge(get_extents(uncovered));
		bbox.merge(get_extents(grown_paths));
		SVG svg("c:\\data\\temp\\test_if_solid_surface_filled.svg", bbox);
		svg.draw(expolygon);
		svg.draw(uncovered, "red");
		svg.Close();
	}
#endif

    return uncovered.empty(); // solid surface is fully filled
}

TEST_CASE("Sparse plane-path anchors match the printed infill", "[Fill][InternalBridge][Regression]")
{
    // Orca: Compare generated anchors with actual extrusion across plane-path patterns,
    // multiline and rotations; an origin shift must not pass as valid support.
    // Ultra has no sparse_infill_smooth_factor / separated_infills, so those
    // dimensions from OrcaSlicer#15206 are omitted.
    const std::string pattern = GENERATE("hilbertcurve", "octagramspiral", "archimedeanchords");
    const int multiline = GENERATE(1, 2);
    const bool rotated = GENERATE(false, true);
    CAPTURE(pattern, multiline, rotated);

    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "15%"},
                                   {"fill_multiline", multiline},
                                   {"infill_direction", 45},
                                   {"sparse_infill_rotate_template", rotated ? "0,25,50" : ""},
                                   {"align_infill_direction_to_model", rotated},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"resolution", 0.012}});
    Print print;
    Model model;
    Slic3r::Test::init_print({make_cube(30, 24, 1)}, print, model, config, false);
    if (rotated) {
        model.objects.front()->instances.front()->set_rotation(Vec3d(0., 0., Geometry::deg2rad(23.)));
        print.apply(model, config);
    }
    print.process();

    const Layer &layer = *print.objects().front()->get_layer(4);
    Polylines printed;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (entity->role() == erInternalInfill)
                entity->collect_polylines(printed);
    REQUIRE_FALSE(printed.empty());
    const AABBTreeLines::LinesDistancer<Line> printed_tree(to_lines(printed));

    // Orca: Exclude perimeter connections: anchoring and extrusion can trim those differently.
    const Polylines anchors = intersection_pl(layer.generate_sparse_infill_polylines_for_anchoring(nullptr, nullptr),
                                              shrink(to_polygons(layer.lslices), scale_(3.)));
    REQUIRE_FALSE(anchors.empty());
    double max_distance = 0.;
    for (const Polyline &path : anchors)
        for (const Point &point : path.equally_spaced_points(scale_(0.25)))
            max_distance = std::max(max_distance, printed_tree.distance_from_lines<false>(point));
    // Orca: Allow only the configured simplification tolerance; infill-scale offsets
    // would hide anchors that no longer coincide with printed lines.
    CHECK(unscale<double>(max_distance) <= config.opt_float("resolution"));
}

TEST_CASE("Locked Zag bands fall back for patterns that need per-object state", "[Fill][LockedZag]")
{
    // adaptivecubic, supportcubic and lightning are left out of the locked_sk*_infill_pattern menus
    // because their fillers need an octree / generator that is only built when a region's own sparse
    // pattern asks for one. The loaders replace such a name with "default" (ConfigOptionDef::enum_values_only);
    // a value set past them must not dereference the missing state either - the band keeps the
    // Locked Zag filler's own pattern instead.
    const InfillPattern pattern = GENERATE(ipAdaptiveCubic, ipSupportCubic, ipLightning);
    const bool          in_skin = GENERATE(false, true);
    CAPTURE(pattern, in_skin);

    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", "lockedzag"},
                                   {"sparse_infill_density", "20%"},
                                   {"locked_skin_infill_pattern", "default"},
                                   {"locked_skeleton_infill_pattern", "default"},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    config.set_key_value(in_skin ? "locked_skin_infill_pattern" : "locked_skeleton_infill_pattern", new ConfigOptionEnum<InfillPattern>(pattern));
    Print print;
    Model model;
    Slic3r::Test::init_print({make_cube(30, 30, 6)}, print, model, config, false);
    print.process();

    const Layer &layer = *print.objects().front()->get_layer(10);
    Polylines printed;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (entity->role() == erInternalInfill)
                entity->collect_polylines(printed);
    CHECK_FALSE(printed.empty());
}

// Slices a 30x30x6 mm cube at 0.2 mm layers (layers 0..29) with the given surface settings.
static void process_surface_density_cube(Print &print, Model &model, std::initializer_list<ConfigBase::SetDeserializeItem> items)
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"top_shell_layers", 4},
                                   {"bottom_shell_layers", 3},
                                   {"sparse_infill_density", "15%"}});
    config.set_deserialize_strict(items);
    Slic3r::Test::init_print({make_cube(30, 30, 6)}, print, model, config, false);
    print.process();
}

static Polylines fill_polylines(const Layer &layer, ExtrusionRole role)
{
    Polylines out;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (entity->role() == role)
                entity->collect_polylines(out);
    return out;
}

static double fill_length_mm(const Polylines &polylines)
{
    return std::accumulate(polylines.begin(), polylines.end(), 0.,
                           [](double acc, const Polyline &pl) { return acc + unscale<double>(pl.length()); });
}

TEST_CASE("Top and bottom surface density", "[Fill][SurfaceDensity]")
{
    Print print;
    Model model;

    SECTION("0% top surface density prints only the walls on the top layer") {
        // Fillers divide their line spacing by the density, so a 0% top surface must be dropped
        // before it reaches them rather than filled with an infinite spacing.
        process_surface_density_cube(print, model, {{"top_surface_density", "0%"}});
        const Layer &top = *print.objects().front()->get_layer(29);
        CHECK(fill_polylines(top, erTopSolidInfill).empty());
        CHECK_FALSE(top.regions().front()->perimeters.entities.empty());
    }

    SECTION("A lower top surface density spaces the top lines apart") {
        process_surface_density_cube(print, model, {{"top_surface_density", "100%"}});
        const double full = fill_length_mm(fill_polylines(*print.objects().front()->get_layer(29), erTopSolidInfill));
        Print print_half;
        Model model_half;
        process_surface_density_cube(print_half, model_half, {{"top_surface_density", "50%"}});
        const double half = fill_length_mm(fill_polylines(*print_half.objects().front()->get_layer(29), erTopSolidInfill));
        CAPTURE(full, half);
        REQUIRE(full > 0.);
        CHECK(half > 0.3 * full);
        CHECK(half < 0.75 * full);
    }

    SECTION("A lower bottom surface density spaces the bottom lines apart") {
        process_surface_density_cube(print, model, {{"bottom_surface_density", "100%"}});
        const double full = fill_length_mm(fill_polylines(*print.objects().front()->get_layer(0), erBottomSurface));
        Print print_half;
        Model model_half;
        process_surface_density_cube(print_half, model_half, {{"bottom_surface_density", "50%"}});
        const double half = fill_length_mm(fill_polylines(*print_half.objects().front()->get_layer(0), erBottomSurface));
        CAPTURE(full, half);
        REQUIRE(full > 0.);
        CHECK(half > 0.3 * full);
        CHECK(half < 0.75 * full);
    }
}

TEST_CASE("Undertop surface pattern fills the solid layer under a sparse top", "[Fill][SurfaceDensity]")
{
    // Share of the printed length running parallel to the cube's X or Y edges. Concentric rings on a
    // square are axis-aligned; the default monotonic solid infill runs at 45 degrees.
    auto axis_aligned_share = [](const Polylines &polylines) {
        double aligned = 0., total = 0.;
        for (const Polyline &pl : polylines)
            for (const Line &line : pl.lines()) {
                const Vec2d  d   = (line.b - line.a).cast<double>();
                const double len = d.norm();
                total += len;
                if (std::min(std::abs(d.x()), std::abs(d.y())) < 0.1 * len)
                    aligned += len;
            }
        return total > 0. ? aligned / total : 0.;
    };

    const std::string undertop = GENERATE("default", "concentric");
    const std::string density  = GENERATE("50%", "100%");
    CAPTURE(undertop, density);

    Print print;
    Model model;
    process_surface_density_cube(print, model, {{"top_surface_density", density}, {"undertop_surface_pattern", undertop}});
    // Layer 28 is the solid layer directly under the top skin on layer 29.
    const Polylines under_top = fill_polylines(*print.objects().front()->get_layer(28), erSolidInfill);
    REQUIRE_FALSE(under_top.empty());
    const double share = axis_aligned_share(under_top);
    CAPTURE(share);
    // The undertop pattern only takes over while the top surface is sparse enough to show it.
    if (undertop == "concentric" && density == "50%")
        CHECK(share > 0.8);
    else
        CHECK(share < 0.5);
}

TEST_CASE("Gyroid infill of an object matches the infill of a larger object with the same center", "[Fill]")
{
    // Orca #16002: both the parametric waves and (since the #13379 port) the optimized
    // marching-squares branch. DensityAdjust and AABBTreeLines::LinesDistancer both exist on Edge;
    // the test uses them as upstream does.
    const bool   optimized = GENERATE(false, true);
    const int    multiline = GENERATE(1, 2);
    const float  density   = GENERATE(0.05f, 0.2f);
    const double spacing   = 0.45;
    CAPTURE(optimized, multiline, density);

    auto circle = [](double radius) {
        Polygon contour = make_circle_num_segments(scale_(radius), 120);
        contour.translate(Point::new_scale(100., 60.));
        return ExPolygon(std::move(contour));
    };
    const ExPolygon object = circle(20.);
    const ExPolygon larger = circle(30.);
    auto fill = [optimized, multiline, density, spacing](const ExPolygon &region, double z) {
        std::unique_ptr<Fill> filler(Fill::new_from_type(ipGyroid));
        filler->spacing = spacing;
        filler->angle   = float(M_PI / 7.);
        filler->z       = z;

        FillParams params;
        params.density          = density;
        params.multiline        = multiline;
        params.gyroid_optimized = optimized;
        params.dont_adjust      = true;
        Surface surface(stInternal, region);
        return filler->fill_surface(&surface, params);
    };
    // Away from the boundary of the object, where both are clipped and connected the same way.
    const Polygons inner = shrink(to_polygons(object), scale_(1.));
    auto farthest = [&inner](const Polylines &from, const Polylines &to) {
        const AABBTreeLines::LinesDistancer<Line> tree(to_lines(to));
        double distance = 0.;
        for (const Polyline &path : intersection_pl(from, inner))
            for (const Point &point : path.equally_spaced_points(scale_(0.2)))
                distance = std::max(distance, tree.distance_from_lines<false>(point));
        return unscale<double>(distance);
    };

    // Multiline 1 reproduces the larger object's waves to 10 um. With multiline > 1 the interleaved
    // waves are generated per bounding box (the accepted G-code change of this PR for multiline
    // 2-5: the result can move slightly with the bbox), so two bboxes of the same center differ a
    // little more: 12.6 um at multiline 2, density 0.05, z=17.38 on MSVC (deterministic), far below
    // the 0.45 mm line spacing. A real phase shift is a large fraction of the wave period (the
    // pinned multiline-1 test below catches that), so 20 um stays meaningful. Multiline 1 keeps 10 um.
    // Marching squares (the optimized branch) simplifies rings that start elsewhere in each object,
    // so it gets upstream's SPARSE_INFILL_RESOLUTION + 10 um. With multiline 2 our multiline_fill offsets
    // those simplified rings per bounding box (see above), which moved a copy by 82 um at density 0.05,
    // z=2.897 on MSVC: still under a fifth of the 0.45 mm spacing, so 0.1 mm is allowed there.
    const double tolerance = optimized ? (multiline > 1 ? 0.1 : SPARSE_INFILL_RESOLUTION + 0.01) : (multiline > 1 ? 0.02 : 0.01);
    // Half a z period of the waves, through both switches between horizontal and vertical waves.
    const double wave_distance = spacing * multiline / (density * FillGyroid::DensityAdjust);
    for (int step = 0; step <= 8; ++step) {
        const double z = wave_distance * M_PI * step / 8.;
        CAPTURE(z);
        const Polylines paths = fill(object, z);
        REQUIRE_FALSE(paths.empty());
        const Polylines reference = fill(larger, z);
        CHECK(farthest(reference, paths) < tolerance);
        CHECK(farthest(paths, reference) < tolerance);
    }
}

TEST_CASE("Gyroid multiline-1 waves stay pinned and cover the contour edge", "[Fill]")
{
    // The same-center case above shrinks 1 mm inward, so it stays green on main and
    // would miss a global phase shift or a dropped strip at the bbox edge. These
    // pins are world-mm vertices of the phase-preserving generator (multiline 1,
    // density 0.2, spacing 0.45, angle = π/4 so CorrectionAngle cancels).
    // fill_surface insets the 10..50 mm square by 0.5*spacing first (overlap 0),
    // so the filled region is 10.225..49.775. At z=0 the waves run along Y,
    // ~2.90 mm apart; the last kept wave spans x=46.921..48.370 and the next
    // (49.818..51.266) is clipped, so min_right is 1.6305 mm from x=50, not 0.225.
    const double spacing = 0.45;
    const float  density = 0.2f;
    FillParams params;
    params.density           = density;
    params.multiline         = 1;
    params.dont_adjust       = true;
    params.anchor_length     = 0.f;
    params.anchor_length_max = 0.f; // dont_connect: keep wave vertices unjoined

    Polygon square{
        Point::new_scale(10., 10.), Point::new_scale(50., 10.),
        Point::new_scale(50., 50.), Point::new_scale(10., 50.)
    };
    auto fill_at = [&](double z) {
        std::unique_ptr<Fill> filler(Fill::new_from_type(ipGyroid));
        filler->spacing = spacing;
        filler->angle   = float(M_PI / 4.);
        filler->z       = z;
        Surface surface(stInternal, ExPolygon(square));
        return filler->fill_surface(&surface, params);
    };
    auto pin_ok = [](const Polylines &paths, double x, double y, double tol) {
        const AABBTreeLines::LinesDistancer<Line> tree(to_lines(paths));
        const Point q = Point::new_scale(x, y);
        const double d = unscale<double>(tree.distance_from_lines<false>(q));
        CAPTURE(x, y, d);
        CHECK(d < tol);
    };

    const Polylines paths0 = fill_at(0.);
    REQUIRE_FALSE(paths0.empty());
    const double pin_tol = 0.02;
    // z=0: waves run along Y. A shifted origin moves these by millimetres.
    const double pins_y[][2] = {
        {13.449314, 33.884724},
        {15.211169, 13.606001},
        {24.469603, 30.263524},
        {30.263524, 30.263524},
        {41.851366, 30.263524},
        {46.921046, 31.712004},
    };
    for (const auto &xy : pins_y)
        pin_ok(paths0, xy[0], xy[1], pin_tol);

    // Reach to the original 10..50 mm sides after the 0.5*spacing inset + clip.
    // Pin the four values (tol 0.02): a dropped strip or a looser 1 mm gate on
    // the sparse +X side would miss the real 1.6305 mm right reach.
    double min_left = 1e9, min_right = 1e9, min_bottom = 1e9, min_top = 1e9;
    for (const Polyline &pl : paths0)
        for (const Point &p : pl.points) {
            const double x = unscale<double>(p.x());
            const double y = unscale<double>(p.y());
            min_left   = std::min(min_left,   std::abs(x - 10.));
            min_right  = std::min(min_right,  std::abs(x - 50.));
            min_bottom = std::min(min_bottom, std::abs(y - 10.));
            min_top    = std::min(min_top,    std::abs(y - 50.));
        }
    CAPTURE(min_left, min_right, min_bottom, min_top);
    CHECK(std::abs(min_left   - 0.225)  < 0.02);
    CHECK(std::abs(min_right  - 1.6305) < 0.02);
    CHECK(std::abs(min_bottom - 0.225)  < 0.02);
    CHECK(std::abs(min_top    - 0.225)  < 0.02);

    // Second pin set: z such that the pattern angle is π/2, so waves run along X.
    // At z=0 some X shifts look identical; these Y-separated vertices would not.
    const double z_along_x = (M_PI / 2.) * spacing / (density * FillGyroid::DensityAdjust);
    const Polylines pathsX = fill_at(z_along_x);
    REQUIRE_FALSE(pathsX.empty());
    const double pins_x[][2] = {
        {30.263524, 15.054482},
        {30.263524, 29.539284},
        {13.606001, 29.382597},
        {30.263524, 41.127126},
    };
    for (const auto &xy : pins_x)
        pin_ok(pathsX, xy[0], xy[1], pin_tol);
}

// Ironing path count and total length in mm, over the object's fills and its support fills.
static std::pair<size_t, double> ironing_extent(const Print &print)
{
    size_t paths  = 0;
    double length = 0.;
    auto   accumulate = [&](const ExtrusionEntityCollection &fills) {
        const ExtrusionEntityCollection flat = fills.flatten();
        for (const ExtrusionEntity *entity : flat.entities)
            if (entity->role() == erIroning) {
                ++paths;
                length += unscale<double>(entity->length());
            }
    };
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            accumulate(region->fills);
    for (const SupportLayer *support_layer : print.objects().front()->support_layers()) {
        accumulate(support_layer->support_fills);
        for (const auto &kv : support_layer->interface_by_extruder)
            accumulate(kv.second);
    }
    return {paths, length};
}

TEST_CASE("Concentric fill with zero or invalid spacing returns without hanging", "[Fill][Regression]")
{
    // CLI / 3MF can still load ironing_spacing = 0 (or a negative). The inset loop in
    // FillConcentric never shrinks the region then, so it would run forever. Tiny positive
    // values still make progress; the clamp in make_ironing / SupportParameters is what
    // turns those into IRONING_SPACING_MIN before this filler sees them.
    const double spacing = GENERATE(0., -0.1);
    const bool   arachne = GENERATE(false, true);
    CAPTURE(spacing, arachne);

    std::unique_ptr<Fill> filler(Fill::new_from_type(ipConcentric));
    filler->spacing      = spacing;
    filler->bounding_box = BoundingBox(Point(0, 0), Point::new_scale(20, 20));
    PrintConfig       print_config;
    PrintObjectConfig print_object_config;
    filler->print_config        = &print_config;
    filler->print_object_config = &print_object_config;

    FillParams params;
    params.density      = 1.f;
    params.use_arachne  = arachne;
    params.layer_height = 0.2;
    Surface surface(stTop, ExPolygon({Point(0, 0), Point::new_scale(20, 0),
                                      Point::new_scale(20, 20), Point::new_scale(0, 20)}));

    if (arachne) {
        CHECK(filler->fill_surface_arachne(&surface, params).empty());
    } else {
        CHECK(filler->fill_surface(&surface, params).empty());
    }
}

TEST_CASE("Ironing spacing of 0 is clamped", "[Fill][Ironing]")
{
    // Edge has no filament_ironing_spacing, so only the process-level option is exercised.
    const std::string pattern = GENERATE("rectilinear", "concentric");
    const double      spacing = GENERATE(0., -0.1, 0.001);
    CAPTURE(pattern, spacing);

    auto ironing_for = [&pattern](double line_spacing) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"ironing_type", "top"},
                                       {"ironing_pattern", pattern},
                                       {"ironing_spacing", line_spacing},
                                       {"layer_height", 0.2},
                                       {"initial_layer_print_height", 0.2}});
        Print print;
        Model model;
        Slic3r::Test::init_print({make_cube(20, 20, 6)}, print, model, config, false);
        print.process();
        return ironing_extent(print);
    };

    const std::pair<size_t, double> clamped = ironing_for(spacing);
    const std::pair<size_t, double> minimum = ironing_for(IRONING_SPACING_MIN);
    REQUIRE(minimum.first > 0);
    CHECK(clamped.first == minimum.first);
    CHECK(clamped.second == Approx(minimum.second));
}

TEST_CASE("Support ironing spacing of 0 is clamped", "[Fill][Ironing]")
{
    const double spacing = GENERATE(0., -0.1, 0.001);
    CAPTURE(spacing);

    auto ironing_for = [](double line_spacing) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"enable_support", "1"},
                                       {"support_type", "normal(auto)"},
                                       {"support_style", "grid"},
                                       {"support_on_build_plate_only", "0"},
                                       {"support_interface_top_layers", "2"},
                                       {"support_ironing", "1"},
                                       {"support_ironing_pattern", "concentric"},
                                       {"support_ironing_spacing", line_spacing},
                                       {"layer_height", 0.2},
                                       {"initial_layer_print_height", 0.2}});
        Print print;
        Model model;
        // init_print() calls ensure_on_bed(), so a translated cube would sit on the plate
        // and never grow supports. A short pillar with a larger slab still has overhangs.
        TriangleMesh mesh = make_cube(4., 4., 8.);
        TriangleMesh slab = make_cube(12., 12., 3.);
        slab.translate(-4.f, -4.f, 8.f);
        mesh.merge(slab);
        Slic3r::Test::init_print({mesh}, print, model, config, false);
        print.process();
        REQUIRE_FALSE(print.objects().front()->support_layers().empty());
        return ironing_extent(print);
    };

    const std::pair<size_t, double> clamped = ironing_for(spacing);
    const std::pair<size_t, double> minimum = ironing_for(IRONING_SPACING_MIN);
    REQUIRE(minimum.first > 0);
    CHECK(clamped.first == minimum.first);
    CHECK(clamped.second == Approx(minimum.second));
}

// Length-weighted dominant direction of the layer's role_wanted extrusions, whole degrees
// [0, 180), or -1 if it has none. Needs a line pattern such as monotonic or rectilinear.
template<typename RolePred> static int dominant_fill_angle(const Layer &layer, RolePred role_wanted)
{
    std::map<int, double> weight_per_degree;

    auto account = [&weight_per_degree, &role_wanted](const ExtrusionPath &path) {
        if (!role_wanted(path.role()))
            return;
        const Points &pts = path.polyline.points;
        for (size_t i = 1; i < pts.size(); ++i) {
            const double dx = double(pts[i].x() - pts[i - 1].x());
            const double dy = double(pts[i].y() - pts[i - 1].y());
            const double len = std::hypot(dx, dy);
            if (len <= 0.)
                continue;
            int deg = int(std::lround(Geometry::rad2deg(std::atan2(dy, dx)))) % 180;
            if (deg < 0)
                deg += 180;
            weight_per_degree[deg] += len;
        }
    };

    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities) {
            if (auto *path = dynamic_cast<const ExtrusionPath *>(entity))
                account(*path);
            else if (auto *multi = dynamic_cast<const ExtrusionMultiPath *>(entity))
                for (const ExtrusionPath &p : multi->paths)
                    account(p);
            else if (auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
                for (const ExtrusionPath &p : loop->paths)
                    account(p);
        }

    if (weight_per_degree.empty())
        return -1;
    return std::max_element(weight_per_degree.begin(), weight_per_degree.end(),
                            [](const auto &a, const auto &b) { return a.second < b.second; })->first;
}

template<typename RolePred> static std::vector<int> angles_per_layer(const Print &print, RolePred role_wanted)
{
    std::vector<int> angles;
    for (const Layer *layer : print.objects().front()->layers())
        angles.push_back(dominant_fill_angle(*layer, role_wanted));
    return angles;
}

static bool solid_role(ExtrusionRole role) { return is_solid_infill(role) && role != erIroning; }
static bool sparse_role(ExtrusionRole role) { return role == erInternalInfill; }

TEST_CASE("Ironing flow calibration grows the ironing flow from left to right", "[Fill][Ironing][Calib]")
{
    const double min_flow = 10.;
    const double max_flow = 60.;

    Print print;
    Model model;
    Slic3r::Test::init_print({make_cube(60, 15, 2)}, print, model,
                             {{"ironing_type", "topmost"},
                              {"ironing_pattern", "rectilinear"},
                              {"ironing_flow", "10%"},
                              // Lines along Y, so that each line has its own flow.
                              {"ironing_angle", 90},
                              {"ironing_angle_fixed", 1},
                              {"layer_height", 0.2}});
    Calib_Params params;
    params.mode  = CalibMode::Calib_Ironing_Flow;
    params.start = min_flow;
    params.end   = max_flow;
    print.set_calib_params(params);
    print.process();

    REQUIRE(dominant_fill_angle(*print.objects().front()->layers().back(),
                                [](ExtrusionRole role) { return role == erIroning; }) == 90);

    // Flow of every ironing segment, from left to right.
    std::vector<std::pair<coord_t, double>> flows;
    for (const LayerRegion *region : print.objects().front()->layers().back()->regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (auto *path = dynamic_cast<const ExtrusionPath *>(entity); path && path->role() == erIroning)
                for (size_t i = 1; i < path->polyline.points.size(); ++i)
                    flows.emplace_back((path->polyline.points[i - 1].x() + path->polyline.points[i].x()) / 2, path->mm3_per_mm);
    REQUIRE(flows.size() > 10);
    std::sort(flows.begin(), flows.end());

    for (size_t i = 1; i < flows.size(); ++i) {
        CAPTURE(i, flows[i - 1].second, flows[i].second);
        CHECK(flows[i].second >= flows[i - 1].second - 1e-9);
    }
    // The 5 mm side strips are ironed at the minimum and maximum flows.
    CHECK(flows.back().second / flows.front().second == Approx(max_flow / min_flow).epsilon(1e-3));
}

TEST_CASE("Ironing flow calibration reverses the rear band so bed tilt can be compared", "[Fill][Ironing][Calib]")
{
    const double min_flow = 10.;
    const double max_flow = 60.;

    TriangleMesh front = make_cube(60., 15., 2.);
    TriangleMesh rear  = make_cube(60., 15., 2.);
    rear.translate(0.f, 20.f, 0.f);
    front.merge(rear);

    Print print;
    Model model;
    Slic3r::Test::init_print({front}, print, model,
                             {{"ironing_type", "topmost"},
                              {"ironing_pattern", "rectilinear"},
                              {"ironing_flow", "10%"},
                              {"ironing_angle", 90},
                              {"ironing_angle_fixed", 1},
                              {"layer_height", 0.2}});
    Calib_Params params;
    params.mode  = CalibMode::Calib_Ironing_Flow;
    params.start = min_flow;
    params.end   = max_flow;
    print.set_calib_params(params);
    print.process();

    const coord_t split_y = (print.objects().front()->bounding_box().min.y() + print.objects().front()->bounding_box().max.y()) / 2;
    std::vector<std::pair<coord_t, double>> front_flows;
    std::vector<std::pair<coord_t, double>> rear_flows;
    for (const LayerRegion *region : print.objects().front()->layers().back()->regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (auto *path = dynamic_cast<const ExtrusionPath *>(entity); path && path->role() == erIroning)
                for (size_t i = 1; i < path->polyline.points.size(); ++i) {
                    const coord_t x = (path->polyline.points[i - 1].x() + path->polyline.points[i].x()) / 2;
                    const coord_t y = (path->polyline.points[i - 1].y() + path->polyline.points[i].y()) / 2;
                    (y < split_y ? front_flows : rear_flows).emplace_back(x, path->mm3_per_mm);
                }
    REQUIRE(front_flows.size() > 10);
    REQUIRE(rear_flows.size() > 10);
    std::sort(front_flows.begin(), front_flows.end());
    std::sort(rear_flows.begin(), rear_flows.end());

    for (size_t i = 1; i < front_flows.size(); ++i)
        CHECK(front_flows[i].second >= front_flows[i - 1].second - 1e-9);
    for (size_t i = 1; i < rear_flows.size(); ++i)
        CHECK(rear_flows[i].second <= rear_flows[i - 1].second + 1e-9);
    CHECK(front_flows.back().second / front_flows.front().second == Approx(max_flow / min_flow).epsilon(1e-3));
    CHECK(rear_flows.front().second / rear_flows.back().second == Approx(max_flow / min_flow).epsilon(1e-3));
}

TEST_CASE("Ironing flow calibration with a 0% start keeps the zero-flow pieces and exports", "[Fill][Ironing][Calib]")
{
    Print print;
    Model model;
    Slic3r::Test::init_print({make_cube(60, 15, 2)}, print, model,
                             {{"ironing_type", "topmost"},
                              {"ironing_pattern", "rectilinear"},
                              {"ironing_angle", 90},
                              {"ironing_angle_fixed", 1},
                              {"layer_height", 0.2}});
    Calib_Params params;
    params.mode  = CalibMode::Calib_Ironing_Flow;
    params.start = 0.;
    params.end   = 50.;
    print.set_calib_params(params);
    print.process();

    size_t zero_flow = 0, positive_flow = 0;
    for (const LayerRegion *region : print.objects().front()->layers().back()->regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (auto *path = dynamic_cast<const ExtrusionPath *>(entity); path && path->role() == erIroning) {
                CHECK(path->polyline.is_valid());
                CHECK(path->mm3_per_mm >= 0.);
                (path->mm3_per_mm == 0. ? zero_flow : positive_flow) += 1;
            }
    // The pieces under the 5 mm start strip are not dropped.
    CHECK(zero_flow > 0);
    CHECK(positive_flow > zero_flow);

    // G-code export must go through the zero-flow paths without an assertion or an infinite speed.
    const std::string gcode = Slic3r::Test::gcode(print);
    CHECK(gcode.find("G1 F") != std::string::npos);
    std::istringstream stream(gcode);
    std::string        line;
    bool               bad_number = false;
    while (std::getline(stream, line)) {
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        const std::string move = line.substr(0, line.find(';'));
        if (move.find("inf") != std::string::npos || move.find("nan") != std::string::npos)
            bad_number = true;
    }
    CHECK(! bad_number);
}

TEST_CASE("Infill rotation template is unaffected by a raft", "[Fill][Regression]")
{
    // More angles than raft layers, so a raft cannot alias back to the same angle.
    const std::string template_string = GENERATE("+45", "0,25,50,75,100,125,150");
    const int raft_layers = GENERATE(1, 3);
    CAPTURE(template_string, raft_layers);

    auto angles_for = [&template_string](int rafts) {
        Print print;
        // 100% density makes every layer solid, so the template shows on all 100, not just shells.
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"solid_infill_rotate_template", template_string},
                                             {"sparse_infill_density", "100%"},
                                             {"internal_solid_infill_pattern", "monotonic"},
                                             {"layer_height", 0.2},
                                             {"raft_layers", rafts}});
        return angles_per_layer(print, solid_role);
    };

    const std::vector<int> without_raft = angles_for(0);
    const std::vector<int> with_raft    = angles_for(raft_layers);

    REQUIRE(without_raft.size() == 100);
    REQUIRE(with_raft.size() == without_raft.size());
    REQUIRE(std::count(without_raft.begin(), without_raft.end(), -1) == 0);
    CHECK(with_raft == without_raft);
}

TEST_CASE("Sparse infill rotation template turns the infill layer by layer", "[Fill]")
{
    const std::vector<int> expected_cycle = {0, 25, 50, 75, 100, 125, 150};

    Print print;
    // No shells, so every layer is sparse infill rather than solid.
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 10)}, print,
                                        {{"sparse_infill_rotate_template", "0,25,50,75,100,125,150"},
                                         {"sparse_infill_density", "40%"},
                                         {"sparse_infill_pattern", "rectilinear"},
                                         {"top_shell_layers", 0},
                                         {"bottom_shell_layers", 0},
                                         {"layer_height", 0.2}});

    const std::vector<int> angles = angles_per_layer(print, sparse_role);
    REQUIRE(angles.size() == 50);
    REQUIRE(std::count(angles.begin(), angles.end(), -1) == 0);

    std::vector<int> expected;
    for (size_t i = 0; i < angles.size(); ++i)
        expected.push_back(expected_cycle[i % expected_cycle.size()]);
    CHECK(angles == expected);
}

TEST_CASE("Infill rotation template layer count modifier holds each angle for N layers", "[Fill]")
{
    Print print;
    // "+45#2" turns 45 degrees every 2 layers, so equal angles come in pairs.
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 10)}, print,
                                        {{"solid_infill_rotate_template", "+45#2"},
                                         {"sparse_infill_density", "100%"},
                                         {"internal_solid_infill_pattern", "monotonic"},
                                         {"layer_height", 0.2}});

    const std::vector<int> angles = angles_per_layer(print, solid_role);
    REQUIRE(angles.size() == 50);
    REQUIRE(std::count(angles.begin(), angles.end(), -1) == 0);

    std::vector<int> run_lengths;
    for (size_t i = 0; i < angles.size();) {
        size_t j = i;
        while (j < angles.size() && angles[j] == angles[i])
            ++j;
        run_lengths.push_back(int(j - i));
        i = j;
    }
    // The first and last runs can be clipped by the start and end of the object.
    REQUIRE(run_lengths.size() > 3);
    const std::vector<int> interior(run_lengths.begin() + 1, run_lengths.end() - 1);
    CHECK(std::count(interior.begin(), interior.end(), 2) == int(interior.size()));
}

// EdgeSlicer: the angles (in degrees) of the first layers of a sliced object for a list of rotation templates, worked out
// on a thread of their own: a template that never ends then fails the test instead of blocking the test run.
struct TemplateAngles
{
    std::vector<std::string>         templates;
    std::vector<std::vector<double>> angles; // of each template
    std::atomic<size_t>              done { 0 };
    Print                            print;
};

static std::shared_ptr<TemplateAngles> angles_of_templates(std::vector<std::string> templates, double fixed_angle = 45.)
{
    auto run = std::make_shared<TemplateAngles>();
    run->templates = std::move(templates);
    run->angles.resize(run->templates.size());
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 4)}, run->print,
                                         {{"layer_height", 0.2}, {"initial_layer_print_height", 0.2}});
    // On a time-out the thread is left spinning; it owns all it reads.
    std::thread([run, fixed_angle]() {
        const PrintObject *object = run->print.objects().front();
        for (size_t i = 0; i < run->templates.size(); ++i) {
            for (const Layer *layer : object->layers())
                run->angles[i].push_back(Geometry::rad2deg(calculate_infill_rotation_angle(object, layer->id(), fixed_angle, run->templates[i])));
            ++run->done;
        }
    }).detach();

    size_t seen  = 0;
    auto   since = std::chrono::steady_clock::now();
    while (seen < run->templates.size() && std::chrono::steady_clock::now() - since < std::chrono::seconds(20)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (const size_t done = run->done; done != seen) {
            seen  = done;
            since = std::chrono::steady_clock::now();
        }
    }
    return run;
}

TEST_CASE("Infill rotation template of a one-time and set-up instructions ends", "[Fill][RotationTemplate][Regression]")
{
    const std::vector<std::pair<std::string, std::vector<double>>> expected = {
        // These never ended: from the second layer on nothing but "+30*" is left, which takes no layer.
        { "90!, +30*",           { 90, 120, 150, 180, 210, 240 } },
        { "45*!, +30*",          { 75, 105, 135, 165, 195, 225 } },
        { "90!, +30*, +10*",     { 90, 130, 170, 210, 250, 290 } },
        { "90!, 45*",            { 90, 45, 45, 45, 45, 45 } },
        { "90!, 45!, +30*",      { 90, 45, 75, 105, 135, 165 } },
        // Their neighbours keep their angles.
        { "90, +30*",            { 90, 120, 90, 120, 90, 120 } },
        { "+30*",                { 30, 60, 90, 120, 150, 180 } },
        { "90!, +30",            { 90, 120, 150, 180, 210, 240 } },
        { "90!, 45*, +30",       { 90, 75, 75, 75, 75, 75 } },
        { "90!, +30*, +10, +5*", { 90, 130, 175, 220, 265, 310 } },
        { "90!",                 { 90, 90, 90, 90, 90, 90 } },
        { "45*2, +10",           { 45, 45, 55, 45, 45, 55 } },
        { "+30, 90!",            { 30, 90, 120, 150, 180, 210 } },
        { "10*0, +20!, +5",      { 30, 35, 15, 15, 15, 15 } },
        { "0/2, 90N2",           { 0, 0, 90, 90, 0, 0 } },
        // On the second layer the repeated range of half a layer starts where it ends. The layer gets the angle at the end of
        // the range: the full turn, or none for a reversed ("-") or falling ("u") joint, and the full turn for both.
        { "+30*2/0.5#",          { 60, 30, 90 } },
        { "+30*2/-0.5#",         { -30, 0 } },
        { "+30*2u0.5#",          { 30, 0, 60 } },
        { "+30*2u-0.5#",         { 120, 30, 150 } },
        { "-90%*0/0.5'!,5*2n-0.5#, -0%*2l-%,5n-3\"", { 5, 5, 5, 5, 5, 5 } },
        { "-5*0u0.5B, +30*20.5#,T!", { 55, 25, -35, -15 } },
    };
    std::vector<std::string> templates;
    for (const auto &e : expected)
        templates.push_back(e.first);

    const auto run = angles_of_templates(templates);
    INFO("never ends: " << (run->done.load() < templates.size() ? templates[run->done.load()] : std::string("none")));
    REQUIRE(run->done.load() == templates.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(templates[i]);
        REQUIRE(run->angles[i].size() == 20);
        for (size_t layer = 0; layer < expected[i].second.size(); ++layer) {
            CAPTURE(layer);
            CHECK(run->angles[i][layer] == Approx(expected[i].second[layer]).margin(1e-6));
        }
    }
}

TEST_CASE("Every infill rotation template ends", "[Fill][RotationTemplate]")
{
    std::mt19937 rng(20261222);
    auto pick = [&rng](const std::vector<const char *> &from) { return std::string(from[rng() % from.size()]); };
    // The parts of an instruction. One draw per statement: compilers order the draws within an expression differently.
    const std::vector<std::vector<const char *>> parts = {
        {"", "+", "-"}, {"0", "5", "30", "90", "22.5"}, {"", "", "%"}, {"", "", "*", "*0", "*2", "*3"},
        {"", "", "/", "N", "n", "Z", "z", "$", "$", "L", "l", "U", "u", "Q", "q", "~", "^", "|", "#"}, {"", "", "-"},
        {"", "", "1", "3", "0.5", "12"}, {"", "", "mm", "cm", "m", "%", "#", "'", "\"", "B", "T"}, {"", "", "!", "!", "*"}};
    std::vector<std::string> templates;
    // Instructions as the template field lets them through ...
    for (int i = 0; i < 2500; ++i) {
        std::string t;
        for (int n = 1 + int(rng() % 4); n > 0; --n) {
            if (! t.empty())
                t += pick({", ", ",", " "});
            if (rng() % 8 == 0)
                t += pick({"B", "T", "B!", "T!", "#2", "#3!"});
            else
                for (const std::vector<const char *> &part : parts)
                    t += pick(part);
        }
        templates.push_back(std::move(t));
    }
    // ... and any characters it can hold.
    const std::string alphabet = "0123456789.+-*!%/NnZz$LlUuQq~^|#'\"cmBT, +*!, 09";
    for (int i = 0; i < 2500; ++i) {
        std::string t;
        for (int n = 1 + int(rng() % 9); n > 0; --n)
            t += alphabet[rng() % alphabet.size()];
        templates.push_back(std::move(t));
    }

    const auto run = angles_of_templates(templates);
    INFO("never ends: " << (run->done.load() < templates.size() ? templates[run->done.load()] : std::string("none")));
    REQUIRE(run->done.load() == templates.size());
    // The fillers take the angle as a float.
    size_t not_finite = 0;
    for (size_t i = 0; i < templates.size(); ++i) {
        if (std::any_of(run->angles[i].begin(), run->angles[i].end(), [](double a) { return ! std::isfinite(float(a)); })) {
            UNSCOPED_INFO("not an angle: " << templates[i]);
            ++not_finite;
        }
    }
    CHECK(not_finite == 0);
}

TEST_CASE("Arcsine joint of the infill rotation template has an angle at the end of its range", "[Fill][RotationTemplate][Regression]")
{
    // "+45$0.1mm" is shorter than a layer, "+60$0.6mm" ends with a layer up to rounding.
    const auto run = angles_of_templates({"+45$0.1mm", "+60$0.6mm", "+45$3"});
    REQUIRE(run->done.load() == 3);
    for (size_t layer = 0; layer < 20; ++layer) {
        CAPTURE(layer);
        CHECK(run->angles[0][layer] == Approx(45. * (layer + 1)));
        CHECK(std::isfinite(run->angles[1][layer]));
        if (layer % 3 == 2) {
            CHECK(run->angles[1][layer] == Approx(20. * (layer + 1)));
            CHECK(run->angles[2][layer] == Approx(15. * (layer + 1)));
        }
    }
    CHECK(run->angles[2][0] == Approx(17.6322).margin(1e-3));

    // The layers without an angle were printed without infill, top and bottom surface included.
    Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 4)}, print,
                                         {{"sparse_infill_rotate_template", "+45$0.1mm"},
                                          {"solid_infill_rotate_template", "+45$0.1mm"},
                                          {"sparse_infill_pattern", "grid"},
                                          {"layer_height", 0.2},
                                          {"initial_layer_print_height", 0.2}});
    for (const Layer *layer : print.objects().front()->layers()) {
        CAPTURE(layer->id());
        CHECK(std::any_of(layer->regions().begin(), layer->regions().end(), [](const LayerRegion *r) { return ! r->fills.empty(); }));
    }
}

TEST_CASE("Infill rotation template without an angle keeps the infill direction", "[Fill][RotationTemplate][Regression]")
{
    // The template field accepts "B" and "T!". Without a list of angles this was a division by zero.
    const auto run = angles_of_templates({"B", "T!", " ", ","}, 30.);
    REQUIRE(run->done.load() == 4);
    for (const std::vector<double> &angles : run->angles)
        CHECK(std::all_of(angles.begin(), angles.end(), [](double a) { return std::abs(a - 30.) < 1e-9; }));
}

TEST_CASE("Z anti-aliasing keeps the infill rotation template's step", "[Fill]")
{
    Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 10)}, print,
                                        {{"solid_infill_rotate_template", "+45"},
                                         {"sparse_infill_density", "100%"},
                                         {"internal_solid_infill_pattern", "monotonic"},
                                         {"zaa_enabled", 1},
                                         {"zaa_min_z", 0.05},
                                         {"layer_height", 0.2}});

    // Z contouring varies the layer heights, so the layer count is not 10mm / 0.2mm here.
    const std::vector<int> angles = angles_per_layer(print, solid_role);
    REQUIRE(angles.size() > 10);
    REQUIRE(std::count(angles.begin(), angles.end(), -1) == 0);

    // Z contouring may change when the template advances, but each step must still be 45 degrees.
    int steps = 0;
    for (size_t i = 1; i < angles.size(); ++i) {
        const int delta = ((angles[i] - angles[i - 1]) % 180 + 180) % 180;
        CAPTURE(i, angles[i - 1], angles[i]);
        // Split rather than "delta == 0 || delta == 45" so Catch2 can show the operands.
        REQUIRE(delta % 45 == 0);
        REQUIRE(delta <= 45);
        steps += delta == 45;
    }
    CHECK(steps > 0);
}

TEST_CASE("Solid infill direction offsets every layer when no template is set", "[Fill]")
{
    auto angles_for = [](int direction) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 10)}, print,
                                            {{"solid_infill_direction", direction},
                                             {"sparse_infill_density", "100%"},
                                             {"internal_solid_infill_pattern", "monotonic"},
                                             {"layer_height", 0.2}});
        return angles_per_layer(print, solid_role);
    };

    const std::vector<int> at_0  = angles_for(0);
    const std::vector<int> at_30 = angles_for(30);
    REQUIRE(at_0.size() == at_30.size());
    REQUIRE(std::count(at_0.begin(), at_0.end(), -1) == 0);

    for (size_t i = 0; i < at_0.size(); ++i) {
        const int delta = ((at_30[i] - at_0[i]) % 180 + 180) % 180;
        CAPTURE(i, at_0[i], at_30[i]);
        CHECK(delta == 30);
    }
}

// Orca #11526 / #13523: the elephant foot layers density thins the internal solid infill of the layers above the
// first one, up to elefant_foot_compensation_layers; the second layer gets the set density and the following
// layers get linearly denser.
TEST_CASE("Elephant foot layers density thins the solid layers above the first one", "[Fill][ElefantFootDensity]")
{
    // Six bottom shell layers: layers 1..5 are internal solid infill, layer 0 the bottom surface.
    auto solid_lengths = [](std::initializer_list<ConfigBase::SetDeserializeItem> items) {
        Print print;
        Model model;
        process_surface_density_cube(print, model, items);
        const PrintObject &object = *print.objects().front();
        std::vector<double> lengths;
        lengths.push_back(fill_length_mm(fill_polylines(*object.get_layer(0), erBottomSurface)));
        for (int layer = 1; layer <= 5; ++layer)
            lengths.push_back(fill_length_mm(fill_polylines(*object.get_layer(layer), erSolidInfill)));
        return lengths;
    };

    SECTION("The default is 100% and changes nothing") {
        const auto config = DynamicPrintConfig::full_print_config();
        REQUIRE(config.option<ConfigOptionPercent>("elefant_foot_layers_density") != nullptr);
        CHECK(config.option<ConfigOptionPercent>("elefant_foot_layers_density")->value == Approx(100.));

        const std::vector<double> unset         = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3}});
        const std::vector<double> explicit_full = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3},
                                                                 {"elefant_foot_layers_density", "100%"}});
        CHECK(unset == explicit_full);
    }

    SECTION("80% over three layers: 80%, 86.7%, 93.3%, then full density") {
        const std::vector<double> full    = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3}});
        const std::vector<double> thinned = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3},
                                                           {"elefant_foot_layers_density", "80%"}});
        REQUIRE(full.size() == 6);
        REQUIRE(thinned.size() == 6);
        for (double length : full)
            REQUIRE(length > 0.);
        // The bottom surface and the layers above the compensation layers are untouched.
        CHECK(thinned[0] == Approx(full[0]));
        CHECK(thinned[4] == Approx(full[4]));
        CHECK(thinned[5] == Approx(full[5]));
        // Fillers divide their line spacing by the density, so the printed length scales with it.
        const double expected[] = {0.8, 1. - 0.2 * 2. / 3., 1. - 0.2 / 3.};
        for (int layer = 1; layer <= 3; ++layer) {
            const double ratio = thinned[layer] / full[layer];
            CAPTURE(layer, ratio, expected[layer - 1]);
            CHECK(ratio == Approx(expected[layer - 1]).margin(0.05));
        }
        // #13523: denser going up, not sparser.
        CHECK(thinned[1] < thinned[2]);
        CHECK(thinned[2] < thinned[3]);
    }

    SECTION("EdgeSlicer: not applied on a raft, like the elephant foot compensation itself") {
        const std::vector<double> full    = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3},
                                                           {"raft_layers", 2}});
        const std::vector<double> thinned = solid_lengths({{"bottom_shell_layers", 6}, {"elefant_foot_compensation_layers", 3},
                                                           {"raft_layers", 2}, {"elefant_foot_layers_density", "80%"}});
        CHECK(thinned == full);
    }
}

// Orca: the spiral inset pattern chains the concentric loops into a single continuous path per
// island, so it has to cope with the degenerate loops offsetting leaves behind and it must not join
// loops that only look adjacent. (Ported from OrcaSlicer #15085.)
namespace {

Slic3r::Polylines spiral_inset_fill(const Slic3r::ExPolygon &surface_shape, double spacing, float density = 1.f,
                                    Slic3r::SurfaceFillOrder fill_order = Slic3r::SurfaceFillOrder::Default)
{
    std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("spiralinset"));
    filler->spacing = spacing;
    // Cancel the half-spacing contraction fill_surface() applies, so the filler sees the shape as given.
    filler->overlap = 0.5 * spacing;

    Slic3r::FillParams fill_params;
    fill_params.density     = density;
    fill_params.dont_adjust = true;
    fill_params.fill_order  = fill_order;

    Slic3r::Surface surface(Slic3r::stBottom, surface_shape);
    return filler->fill_surface(&surface, fill_params);
}

Slic3r::ExPolygon spiral_rectangle(double x, double y, double w, double h)
{
    return Slic3r::ExPolygon({Slic3r::Point::new_scale(x, y), Slic3r::Point::new_scale(x + w, y),
                              Slic3r::Point::new_scale(x + w, y + h), Slic3r::Point::new_scale(x, y + h)});
}

// Area of the surface the toolpaths fail to cover, and the largest single patch of it, in mm2. Each
// bead is measured at its own width so the variable width walls are not sold short.
std::pair<double, double> spiral_uncovered_area(const Slic3r::ExPolygon &surface_shape, const Slic3r::Polygons &covered)
{
    double total = 0, biggest = 0;
    for (const Slic3r::ExPolygon &gap : Slic3r::diff_ex(Slic3r::ExPolygons{surface_shape}, Slic3r::union_(covered))) {
        const double area = unscale<double>(unscale<double>(gap.area()));
        total += area;
        biggest = std::max(biggest, area);
    }
    return {total, biggest};
}

Slic3r::Polygons spiral_beads_of(const Slic3r::Polylines &paths, double width)
{
    return Slic3r::offset(paths, float(scale_(0.5 * width)));
}

Slic3r::Polygons spiral_beads_of(const Slic3r::ThickPolylines &paths)
{
    Slic3r::Polygons covered;
    for (const Slic3r::ThickPolyline &path : paths)
        for (size_t i = 0; i + 1 < path.points.size(); ++i) {
            Slic3r::Polyline segment;
            segment.points = {path.points[i], path.points[i + 1]};
            Slic3r::append(covered, Slic3r::offset(Slic3r::Polylines{segment},
                                                  float(0.5 * std::max(path.width[2 * i], path.width[2 * i + 1]))));
        }
    return covered;
}

} // namespace

TEST_CASE("Spiral inset fill drops loops shorter than the end clipping", "[Fill][SpiralInset][Regression]")
{
    // A sliver whose whole perimeter is shorter than the length clipped off the end of a loop, so the
    // clipping consumes the path entirely. Such a loop carries no extrusion and must be dropped
    // rather than kept as an empty path and read back from.
    const double spacing = 0.45;

    Slic3r::Polylines paths;
    REQUIRE_NOTHROW(paths = spiral_inset_fill(spiral_rectangle(0, 0, 0.05, 0.05), spacing));
    for (const Slic3r::Polyline &path : paths)
        CHECK(path.size() >= 2);

    // The same surface at a size the clipping cannot swallow still gets filled.
    REQUIRE_NOTHROW(paths = spiral_inset_fill(spiral_rectangle(0, 0, 5, 5), spacing));
    REQUIRE(paths.size() == 1);
    CHECK(paths.front().size() >= 2);
}

TEST_CASE("Spiral inset fill keeps separate islands on separate paths", "[Fill][SpiralInset]")
{
    // Two lobes joined by a neck narrower than the loop spacing: the inward offsets break the surface
    // into two islands, which cannot share one spiral, and no path may leave the surface.
    const double spacing = 0.45;
    Slic3r::ExPolygon dumbbell = spiral_rectangle(0, 0, 6, 6);
    dumbbell = Slic3r::union_ex(Slic3r::ExPolygons{dumbbell, spiral_rectangle(6, 2.9, 4, 0.2), spiral_rectangle(10, 0, 6, 6)}).front();

    const Slic3r::Polylines paths = spiral_inset_fill(dumbbell, spacing);
    REQUIRE(paths.size() >= 2);

    // Inflate by a hair so that loops sitting exactly on the outline still count as contained.
    const Slic3r::ExPolygons within = Slic3r::offset_ex(dumbbell, float(SCALED_EPSILON));
    REQUIRE(within.size() == 1);
    for (const Slic3r::Polyline &path : paths) {
        CHECK(path.size() >= 2);
        CHECK(within.front().contains(path));
    }
}

TEST_CASE("Spiral inset fill stays connected across sharp corners", "[Fill][SpiralInset][Regression]")
{
    // At a corner of half-angle a, the next ring inward retreats along the bisector by spacing/sin(a),
    // which leaves it several spacings from the end of the ring it continues. Judging the break by
    // distance broke the spiral into loose rings at every spike; nesting is what decides the island.
    const double spacing = 0.45;
    const Slic3r::ExPolygon spike({Slic3r::Point::new_scale(0, 0), Slic3r::Point::new_scale(30, 0),
                                   Slic3r::Point::new_scale(15, 4)});

    const Slic3r::Polylines paths = spiral_inset_fill(spike, spacing);
    CHECK(paths.size() == 1);

    const Slic3r::ExPolygons within = Slic3r::offset_ex(spike, float(SCALED_EPSILON));
    REQUIRE(within.size() == 1);
    for (const Slic3r::Polyline &path : paths)
        CHECK(within.front().contains(path));
}

TEST_CASE("Spiral inset fill starts on a convex corner", "[Fill][SpiralInset][Regression]")
{
    // The only right angle on this outline is the reflex one: the two edges meeting at the origin
    // span 90 degrees exactly as a square corner would, but the material lies outside them. The next
    // ring in steps away from a reflex corner along the bisector instead of hugging it, so starting
    // the spiral there sent it across a long diagonal on every single ring.
    const double spacing = 0.45;
    const Slic3r::ExPolygon notched({Slic3r::Point::new_scale(0, 0), Slic3r::Point::new_scale(0, 10),
                                     Slic3r::Point::new_scale(-16, 18), Slic3r::Point::new_scale(-16, -2),
                                     Slic3r::Point::new_scale(-8, -16), Slic3r::Point::new_scale(18, -16),
                                     Slic3r::Point::new_scale(10, 0)});

    const Slic3r::Polylines paths = spiral_inset_fill(notched, spacing);
    REQUIRE(paths.size() >= 1);

    // Every edge of the outline is at least 45 degrees off the bisector of that reflex corner, and
    // so is every ring offset from it. A long segment running along the bisector can therefore only
    // be the spiral striking out across the rings to reach the next one.
    for (const Slic3r::Polyline &path : paths)
        for (const Slic3r::Line &segment : path.lines()) {
            const Vec2d  v         = (segment.b - segment.a).cast<double>();
            const double direction = std::fmod(std::atan2(v.y(), v.x()) * 180.0 / PI + 180.0, 180.0);
            if (std::abs(direction - 45.0) > 25.0)
                continue;
            CAPTURE(direction, unscale<double>(segment.length()));
            CHECK(segment.length() <= scale_(1.5 * spacing));
        }
}

TEST_CASE("Spiral inset fill closes the gaps with variable width walls", "[Fill][SpiralInset]")
{
    // Fixed width loops cannot fill a region that is not a whole number of lines across and leave the
    // remainder open, which on a ring shows up as a wedge several lines wide. Plain concentric avoids
    // that by building solid surfaces out of Arachne's variable width walls, and so must this pattern.
    const double spacing = 0.45;
    Slic3r::ExPolygon ring = spiral_rectangle(0, 0, 24, 24);
    Slic3r::Polygon   hole;
    for (int i = 0; i < 64; ++i) {
        const double angle = -2.0 * PI * i / 64.0; // clockwise, so it reads as a hole
        hole.points.emplace_back(Slic3r::Point::new_scale(12 + 7.3 * std::cos(angle), 12 + 7.3 * std::sin(angle)));
    }
    ring.holes.emplace_back(hole);

    Slic3r::PrintConfig       print_config;
    Slic3r::PrintObjectConfig object_config;
    auto make_filler = [&]() {
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("spiralinset"));
        filler->spacing             = spacing;
        filler->overlap             = 0.5 * spacing; // cancel the contraction, so both see the same surface
        filler->print_config        = &print_config;
        filler->print_object_config = &object_config;
        return filler;
    };

    Slic3r::FillParams params;
    params.density      = 1.f;
    params.dont_adjust  = false;
    params.layer_height = 0.2;

    const Slic3r::Surface surface(Slic3r::stTop, ring);

    std::unique_ptr<Slic3r::Fill> fixed = make_filler();
    const Slic3r::Polylines fixed_width = fixed->fill_surface(&surface, params);
    REQUIRE(!fixed_width.empty());
    const auto fixed_gaps = spiral_uncovered_area(ring, spiral_beads_of(fixed_width, fixed->spacing));

    params.use_arachne = true;
    std::unique_ptr<Slic3r::Fill> variable = make_filler();
    const Slic3r::ThickPolylines variable_width = variable->fill_surface_arachne(&surface, params);
    REQUIRE(!variable_width.empty());
    const auto variable_gaps = spiral_uncovered_area(ring, spiral_beads_of(variable_width));

    CAPTURE(fixed_gaps.first, fixed_gaps.second, variable_gaps.first, variable_gaps.second);
    // The wedges the fixed width loops leave behind are what the variable width walls take up.
    CHECK(variable_gaps.second < 0.5 * fixed_gaps.second);
    CHECK(variable_gaps.first < fixed_gaps.first);

    // And the walls are still chained into spirals rather than printed one path per wall. The ring is
    // at its narrowest (12 - 7.3) mm across and is filled from both sides, so it is at least this many
    // walls thick there and thicker elsewhere. Arachne's short thin feature walls cannot join a spiral,
    // so only the substantial paths count towards this.
    const size_t walls_across = size_t(2.0 * (12.0 - 7.3) / spacing);
    size_t       spirals      = 0;
    for (const Slic3r::ThickPolyline &path : variable_width)
        if (path.length() > scale_(10.0 * spacing))
            ++spirals;
    CAPTURE(spirals, walls_across, variable_width.size(), fixed_width.size());
    CHECK(2 * spirals < walls_across);
}

// The top/bottom surface fill order (OrcaSlicer #14179, OD2): Default and Outward run the spiral from the
// centre to the edge, Inward from the edge to the centre.
TEST_CASE("Spiral inset fill prints the open walls at the centre end of the spiral", "[Fill][SpiralInset][Regression]")
{
    // Orca #17223. Arachne leaves the middle of this ellipse as an open wall. Printed after an outward spiral, which
    // ends at the edge, it sent the nozzle back across the surface to the centre.
    const double    spacing = 0.45;
    Slic3r::Polygon ellipse;
    for (int i = 0; i < 90; ++i) {
        const double angle = 2.0 * PI * i / 90.0;
        ellipse.points.emplace_back(Slic3r::Point::new_scale(10 * std::cos(angle), 5 * std::sin(angle)));
    }
    const Slic3r::SurfaceFillOrder order = GENERATE(Slic3r::SurfaceFillOrder::Default, Slic3r::SurfaceFillOrder::Inward);
    CAPTURE(int(order));

    Slic3r::PrintConfig       print_config;
    Slic3r::PrintObjectConfig object_config;
    const Slic3r::Surface     surface(Slic3r::stTop, Slic3r::ExPolygon(ellipse));
    auto fill = [&](Slic3r::ExtrusionRole role) {
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("spiralinset"));
        filler->spacing             = spacing;
        filler->overlap             = 0.5 * spacing;
        filler->print_config        = &print_config;
        filler->print_object_config = &object_config;

        Slic3r::FillParams params;
        params.density        = 1.f;
        params.dont_adjust    = false;
        params.layer_height   = 0.2;
        params.use_arachne    = true;
        params.extrusion_role = role;
        params.fill_order     = order;
        return filler->fill_surface_arachne(&surface, params);
    };

    const Slic3r::ThickPolylines paths = fill(Slic3r::erTopSolidInfill);
    REQUIRE(paths.size() > 1);
    // The spiral goes last when it runs outwards and first when it runs inwards.
    const auto spiral = std::max_element(paths.begin(), paths.end(), [](const Slic3r::ThickPolyline &a, const Slic3r::ThickPolyline &b) {
        return a.length() < b.length();
    });
    CHECK(spiral == (order == Slic3r::SurfaceFillOrder::Inward ? paths.begin() : paths.end() - 1));

    // Internal solid infill gets the same walls rather than fixed width loops, which leave gaps.
    const Slic3r::ThickPolylines solid = fill(Slic3r::erSolidInfill);
    REQUIRE(solid.size() == paths.size());
    for (size_t i = 0; i < paths.size(); ++i) {
        CHECK(solid[i].points == paths[i].points);
        CHECK(solid[i].width == paths[i].width);
    }
}

TEST_CASE("Spiral inset fill runs outward from the centre", "[Fill][SpiralInset]")
{
    const Slic3r::SurfaceFillOrder order = GENERATE(Slic3r::SurfaceFillOrder::Default, Slic3r::SurfaceFillOrder::Outward);
    CAPTURE(int(order));
    const double            spacing = 0.45;
    const Slic3r::ExPolygon square  = spiral_rectangle(0, 0, 10, 10);
    const Slic3r::Polylines paths   = spiral_inset_fill(square, spacing, 1.f, order);
    REQUIRE(paths.size() == 1);

    const Slic3r::Point centre = Slic3r::Point::new_scale(5, 5);
    const Slic3r::Polyline &spiral = paths.front();
    CAPTURE(unscale<double>(spiral.first_point().distance_to(centre)), unscale<double>(spiral.last_point().distance_to(centre)));
    // It starts near the middle and ends on the outermost ring, within a spacing of the outline.
    CHECK(spiral.first_point().distance_to(centre) < scale_(2.0 * spacing));
    CHECK(spiral.last_point().distance_to(centre) > scale_(5.0 - 1.5 * spacing));
}

TEST_CASE("Spiral inset fill runs inward with the Inward fill order", "[Fill][SpiralInset]")
{
    const double            spacing = 0.45;
    const Slic3r::ExPolygon square  = spiral_rectangle(0, 0, 10, 10);
    const Slic3r::Polylines outward = spiral_inset_fill(square, spacing, 1.f, Slic3r::SurfaceFillOrder::Default);
    const Slic3r::Polylines inward  = spiral_inset_fill(square, spacing, 1.f, Slic3r::SurfaceFillOrder::Inward);
    REQUIRE(inward.size() == 1);
    REQUIRE(outward.size() == 1);

    const Slic3r::Point centre = Slic3r::Point::new_scale(5, 5);
    const Slic3r::Polyline &spiral = inward.front();
    CAPTURE(unscale<double>(spiral.first_point().distance_to(centre)), unscale<double>(spiral.last_point().distance_to(centre)));
    CHECK(spiral.first_point().distance_to(centre) > scale_(5.0 - 1.5 * spacing));
    CHECK(spiral.last_point().distance_to(centre) < scale_(2.0 * spacing));
    // The same path, only the other way round.
    Slic3r::Polyline reversed = outward.front();
    reversed.reverse();
    CHECK(reversed.points == spiral.points);
}

TEST_CASE("Spiral inset fill is deterministic and covers a solid square", "[Fill][SpiralInset]")
{
    const double            spacing = 0.45;
    const Slic3r::ExPolygon square  = spiral_rectangle(0, 0, 20, 12);

    const Slic3r::Polylines first  = spiral_inset_fill(square, spacing);
    const Slic3r::Polylines second = spiral_inset_fill(square, spacing);
    REQUIRE(first.size() == second.size());
    for (size_t i = 0; i < first.size(); ++i)
        CHECK(first[i].points == second[i].points);

    // Fixed width loops (no Arachne here) leave a sliver in the middle when the width is not a whole
    // number of lines, but the surface is still almost entirely covered.
    const auto gaps = spiral_uncovered_area(square, spiral_beads_of(first, spacing));
    CAPTURE(gaps.first, gaps.second);
    CHECK(gaps.first < 0.05 * 20. * 12.);
    CHECK(gaps.second < 0.04 * 20. * 12.);
}

TEST_CASE("Spiral inset fill at a sparse density stays inside and fills less", "[Fill][SpiralInset]")
{
    const double            spacing = 0.45;
    const Slic3r::ExPolygon square  = spiral_rectangle(0, 0, 20, 20);

    const Slic3r::Polylines solid  = spiral_inset_fill(square, spacing, 1.f);
    const Slic3r::Polylines sparse = spiral_inset_fill(square, spacing, 0.2f);
    REQUIRE(!sparse.empty());

    const Slic3r::ExPolygons within = Slic3r::offset_ex(square, float(SCALED_EPSILON));
    REQUIRE(within.size() == 1);
    double solid_length = 0, sparse_length = 0;
    for (const Slic3r::Polyline &path : solid)
        solid_length += path.length();
    for (const Slic3r::Polyline &path : sparse) {
        CHECK(within.front().contains(path));
        sparse_length += path.length();
    }
    // About a fifth of the solid length; allow slack for the outermost ring both keep.
    CAPTURE(unscale<double>(solid_length), unscale<double>(sparse_length));
    CHECK(sparse_length < 0.35 * solid_length);
    CHECK(sparse_length > 0.1 * solid_length);
}

TEST_CASE("Spiral inset internal solid infill gets the same Arachne walls as a top surface", "[Fill][SpiralInset][Regression]")
{
    // OrcaSlicer #15705 gave internal solid infill fixed width loops, because Arachne's standalone thin walls
    // could become an extra centre plug after the spiral had finished. Orca #17223 prints those walls at the
    // centre end of the spiral instead and gives internal solid infill the variable width walls again: the
    // fixed width loops left gaps. This used to assert the #15705 behaviour.
    const double      spacing = 0.45;
    Slic3r::ExPolygon ring    = spiral_rectangle(0, 0, 24, 24);
    Slic3r::Polygon   hole;
    for (int i = 0; i < 64; ++i) {
        const double angle = -2.0 * PI * i / 64.0;
        hole.points.emplace_back(Slic3r::Point::new_scale(12 + 7.3 * std::cos(angle), 12 + 7.3 * std::sin(angle)));
    }
    ring.holes.emplace_back(hole);

    Slic3r::PrintConfig       print_config;
    Slic3r::PrintObjectConfig object_config;
    auto fill = [&](Slic3r::ExtrusionRole role) {
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("spiralinset"));
        filler->spacing             = spacing;
        filler->overlap             = 0.5 * spacing;
        filler->print_config        = &print_config;
        filler->print_object_config = &object_config;
        Slic3r::FillParams params;
        params.density        = 1.f;
        params.dont_adjust    = false;
        params.layer_height   = 0.2;
        params.use_arachne    = true;
        params.extrusion_role = role;
        const Slic3r::Surface surface(Slic3r::stInternalSolid, ring);
        Slic3r::ThickPolylines out = filler->fill_surface_arachne(&surface, params);
        return std::make_pair(std::move(out), filler->spacing);
    };

    // A top surface varies its widths.
    const auto top = fill(Slic3r::erTopSolidInfill);
    REQUIRE(!top.first.empty());
    coordf_t min_w = std::numeric_limits<coordf_t>::max(), max_w = 0;
    for (const Slic3r::ThickPolyline &path : top.first)
        for (const coordf_t w : path.width) {
            min_w = std::min(min_w, w);
            max_w = std::max(max_w, w);
        }
    CHECK(max_w - min_w > scale_(0.01));

    // Internal solid infill on the same shape gets the same walls.
    const auto internal = fill(Slic3r::erSolidInfill);
    REQUIRE(internal.first.size() == top.first.size());
    for (size_t i = 0; i < top.first.size(); ++i) {
        CHECK(internal.first[i].points == top.first[i].points);
        CHECK(internal.first[i].width == top.first[i].width);
    }
}

// OrcaSlicer #13379: the optional "Z-buckling bias" gyroid. Our FillGyroid is our own grid-anchored
// version (#221); the optimized wave is a separate branch and must leave plain gyroid alone.
namespace {

Slic3r::Polylines gyroid_fill(const Slic3r::ExPolygon &shape, double z, float density, bool optimized)
{
    std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("gyroid"));
    filler->spacing = 0.45;
    filler->angle   = 0.f;
    filler->z       = z;

    Slic3r::FillParams params;
    params.density          = density;
    params.dont_adjust      = true;
    params.layer_height     = 0.2;
    params.gyroid_optimized = optimized;

    Slic3r::Surface surface(Slic3r::stInternal, shape);
    return filler->fill_surface(&surface, params);
}

double total_length_mm(const Slic3r::Polylines &paths)
{
    double length = 0;
    for (const Slic3r::Polyline &path : paths)
        length += unscale<double>(path.length());
    return length;
}

Slic3r::ExPolygon gyroid_square(double size)
{
    return Slic3r::ExPolygon({Slic3r::Point::new_scale(0, 0), Slic3r::Point::new_scale(size, 0),
                              Slic3r::Point::new_scale(size, size), Slic3r::Point::new_scale(0, size)});
}

} // namespace

TEST_CASE("Gyroid optimized flag defaults off and leaves plain gyroid unchanged", "[Fill][Gyroid]")
{
    CHECK_FALSE(Slic3r::FillParams{}.gyroid_optimized);
    CHECK_FALSE(Slic3r::DynamicPrintConfig::full_print_config().opt_bool("gyroid_optimized"));

    const Slic3r::ExPolygon square = gyroid_square(30);
    for (const double z : {0.4, 3.0, 7.2}) {
        CAPTURE(z);
        const Slic3r::Polylines a = gyroid_fill(square, z, 0.15f, false);
        const Slic3r::Polylines b = gyroid_fill(square, z, 0.15f, false);
        REQUIRE(!a.empty());
        REQUIRE(a.size() == b.size());
        for (size_t i = 0; i < a.size(); ++i)
            CHECK(a[i].points == b[i].points);
    }
}

TEST_CASE("Optimized gyroid fills the surface with about the same line length", "[Fill][Gyroid]")
{
    const Slic3r::ExPolygon  square = gyroid_square(30);
    const Slic3r::ExPolygons within = Slic3r::offset_ex(square, float(SCALED_EPSILON));
    REQUIRE(within.size() == 1);

    for (const float density : {0.1f, 0.15f, 0.3f}) {
        for (const double z : {0.4, 3.0, 7.2}) {
            CAPTURE(density, z);
            const Slic3r::Polylines standard  = gyroid_fill(square, z, density, false);
            const Slic3r::Polylines optimized = gyroid_fill(square, z, density, true);
            REQUIRE(!optimized.empty());
            for (const Slic3r::Polyline &path : optimized)
                CHECK(within.front().contains(path));

            // "Filament use is preserved": the per-slice line length stays close to plain gyroid.
            const double l_std = total_length_mm(standard), l_opt = total_length_mm(optimized);
            CAPTURE(l_std, l_opt);
            CHECK(l_opt > 0.75 * l_std);
            CHECK(l_opt < 1.25 * l_std);

            // Deterministic.
            const Slic3r::Polylines again = gyroid_fill(square, z, density, true);
            REQUIRE(again.size() == optimized.size());
            for (size_t i = 0; i < again.size(); ++i)
                CHECK(again[i].points == optimized[i].points);
        }
    }
}

// OrcaSlicer #15205: corner smoothing of more sparse infill patterns.

TEST_CASE("Honeycomb infill rounds its cell corners with the smooth factor", "[Fill][Smoothing]")
{
    // A cell whose sides are several times the line width, so that the corners have room to be rounded.
    const double spacing = 0.45;
    const double density = 0.1;
    auto         fill    = [spacing, density](double smooth_factor) {
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("honeycomb"));
        filler->spacing = spacing;

        FillParams params;
        params.density = float(density);
        params.dont_adjust = true;
        // Keep the fragments apart, so that only the turns of the pattern itself are measured.
        params.anchor_length_max = 0.f;
        params.smooth_factor     = smooth_factor;

        Slic3r::ExPolygon square{ Slic3r::Points{
            Point::new_scale(0., 0.), Point::new_scale(50., 0.), Point::new_scale(50., 50.), Point::new_scale(0., 50.) } };
        Slic3r::Surface surface(stInternal, square);
        return filler->fill_surface(&surface, params);
    };

    // Cosine of the sharpest turn of any of the paths, 1 meaning none of them turns at all.
    auto sharpest_turn_cosine = [](const Slic3r::Polylines &polylines) {
        double sharpest = 1.;
        for (const Polyline &polyline : polylines)
            for (size_t i = 1; i + 1 < polyline.size(); ++i) {
                const Vec2d incoming = (polyline[i] - polyline[i - 1]).cast<double>().normalized();
                const Vec2d outgoing = (polyline[i + 1] - polyline[i]).cast<double>().normalized();
                sharpest = std::min(sharpest, incoming.dot(outgoing));
            }
        return sharpest;
    };
    auto point_count = [](const Slic3r::Polylines &polylines) {
        return std::accumulate(polylines.begin(), polylines.end(), size_t(0),
                               [](size_t count, const Polyline &polyline) { return count + polyline.size(); });
    };

    const Slic3r::Polylines sharp  = fill(0.);
    const Slic3r::Polylines smooth = fill(1.);

    REQUIRE(!sharp.empty());
    REQUIRE(smooth.size() == sharp.size());
    REQUIRE(point_count(smooth) > point_count(sharp));
    // The cell corners turn by 60 degrees; smoothing replaces them by gentle curves.
    REQUIRE(sharpest_turn_cosine(sharp) < 0.6);
    REQUIRE(sharpest_turn_cosine(smooth) > 0.9);
}

// EdgeSlicer (OrcaSlicer #16742 kept for Honeycomb): the honeycomb's simplify(5 * spacing) takes a tolerance
// in millimetres on scaled points, so it only drops a repeated vertex and keeps every real corner. Our
// multiline_fill() still shifts each vertex along its own normal, so it needs that repeated vertex gone.
TEST_CASE("Honeycomb simplify only drops the repeated row joint vertex that multiline needs gone", "[Fill][Regression]")
{
    const float spacing = 0.45f;
    // Two hexagon-like turns with the vertex repeated where one row joins the next.
    const Polyline joined{ Point::new_scale(0., 0.), Point::new_scale(2., 1.15), Point::new_scale(2., 1.15),
                           Point::new_scale(2., 3.46), Point::new_scale(0., 4.61) };
    Polyline simplified = joined;
    simplified.simplify(5 * spacing);
    REQUIRE(simplified.points == Points{ joined[0], joined[1], joined[3], joined[4] });

    FillParams params;
    params.multiline = 2;
    Polylines with_repeat{ joined };
    multiline_fill(with_repeat, params, spacing);
    Polylines without_repeat{ simplified };
    multiline_fill(without_repeat, params, spacing);
    REQUIRE(with_repeat.size() == 2);
    REQUIRE(without_repeat.size() == 2);
    for (size_t line = 0; line < 2; ++line) {
        // The two copies of the repeated vertex get different normals: the extra line jogs at the joint.
        REQUIRE(with_repeat[line][1] != with_repeat[line][2]);
        REQUIRE(without_repeat[line].size() == 4);
    }
}

// Point count, number of turns sharper than 25 degrees and length of the sparse infill of a print.
// A rounded corner is a run of much gentler turns, so smoothing shows up as fewer sharp ones.
// Reversals are turns sharper than 150 degrees: the cusps a path folding back on itself makes.
struct SparseInfillShape {
    size_t point_count { 0 };
    size_t sharp_turns { 0 };
    size_t reversals { 0 };
    size_t path_count { 0 };
    double length { 0. };
    // Orca #17645: digest of every point in the order it is printed. The counts above all survive the same
    // extrusions being joined into different polylines, so only this tells two such fills apart.
    uint64_t sequence { 14695981039346656037ull };
};

static SparseInfillShape sparse_infill_shape(const Print &print)
{
    SparseInfillShape shape;

    auto account = [&shape](const ExtrusionPath &path) {
        if (path.role() != erInternalInfill)
            return;
        const Points &pts = path.polyline.points;
        ++shape.path_count;
        shape.point_count += pts.size();
        for (const Point &pt : pts)
            for (const coord_t coordinate : { pt.x(), pt.y() })
                shape.sequence = (shape.sequence ^ uint64_t(coordinate)) * 1099511628211ull;
        for (size_t i = 1; i < pts.size(); ++i)
            shape.length += (pts[i] - pts[i - 1]).cast<double>().norm();
        for (size_t i = 1; i + 1 < pts.size(); ++i) {
            const Vec2d incoming = (pts[i] - pts[i - 1]).cast<double>();
            const Vec2d outgoing = (pts[i + 1] - pts[i]).cast<double>();
            if (incoming.squaredNorm() > 0. && outgoing.squaredNorm() > 0.) {
                const double cosine = incoming.normalized().dot(outgoing.normalized());
                if (cosine < 0.9)
                    ++shape.sharp_turns;
                if (cosine < -0.866)
                    ++shape.reversals;
            }
        }
    };

    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities) {
                if (auto *path = dynamic_cast<const ExtrusionPath *>(entity))
                    account(*path);
                else if (auto *multi = dynamic_cast<const ExtrusionMultiPath *>(entity))
                    for (const ExtrusionPath &p : multi->paths)
                        account(p);
                else if (auto *loop = dynamic_cast<const ExtrusionLoop *>(entity))
                    for (const ExtrusionPath &p : loop->paths)
                        account(p);
            }
    return shape;
}

TEST_CASE("Lightning infill rounds the turns of its branches with the smooth factor", "[Fill][Smoothing]")
{
    auto shape_for = [](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "lightning"},
                                             {"sparse_infill_density", "15%"},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");

    REQUIRE(sharp.point_count > 0);
    // The branch turns are replaced by curves, which cut the corners off and take more points to
    // describe. The turns where two branches are joined into one path stay sharp.
    REQUIRE(smooth.point_count > sharp.point_count);
    REQUIRE(smooth.sharp_turns < sharp.sharp_turns);
    REQUIRE(smooth.length < sharp.length);
}

TEST_CASE("Concentric infill rounds its loops with the smooth factor", "[Fill][Smoothing]")
{
    auto shape_for = [](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "concentric"},
                                             {"sparse_infill_density", "20%"},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");

    REQUIRE(sharp.point_count > 0);
    REQUIRE(smooth.point_count > sharp.point_count);
    REQUIRE(smooth.sharp_turns < sharp.sharp_turns);
    REQUIRE(smooth.length < sharp.length);
}

TEST_CASE("Cross hatch infill rounds its transition layers with the smooth factor", "[Fill][Smoothing]")
{
    auto shape_for = [](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "crosshatch"},
                                             {"sparse_infill_density", "20%"},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");

    REQUIRE(sharp.point_count > 0);
    REQUIRE(smooth.point_count > sharp.point_count);
    REQUIRE(smooth.sharp_turns < sharp.sharp_turns);
    REQUIRE(smooth.length < sharp.length);
}

// EdgeSlicer: upstream's "Trapezoidal grid infill rounds its corners only with more than one line"
// needs the trapezoidal multiline form from #11435 (Clipper2 multiline infill), which we do not carry.
// EdgeSlicer: the Default strategy keeps the crossing lines at every line count, so only Non-crossing rounds them.
TEST_CASE("Trapezoidal infill rounds its corners only with the non-crossing strategy", "[Fill][Smoothing][InfillStrategy]")
{
    CHECK_FALSE(is_smoothable_infill_pattern(ipGrid, 1));
    CHECK_FALSE(is_smoothable_infill_pattern(ipGrid, 2));
    CHECK_FALSE(is_smoothable_infill_pattern(ipTriangles, 2, InfillStrategy::Crossing));
    CHECK(is_smoothable_infill_pattern(ipStars, 1, InfillStrategy::NonCrossing));
    CHECK(is_smoothable_infill_pattern(ipCubic, 2, InfillStrategy::NonCrossing));
    CHECK_FALSE(is_smoothable_infill_pattern(ipAdaptiveCubic, 2, InfillStrategy::NonCrossing));

    const std::string pattern = GENERATE("grid", "quartercubic");
    const auto [multiline, strategy, non_crossing] = GENERATE(table<int, std::string, bool>({ { 2, "default", false },
                                                                                              { 1, "default", false },
                                                                                              { 1, "non_crossing", true },
                                                                                              { 2, "non_crossing", true },
                                                                                              { 2, "crossing", false } }));
    CAPTURE(pattern, multiline, strategy);
    auto shape_for = [&pattern, multiline = multiline, strategy = strategy](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", pattern},
                                             {"sparse_infill_density", "20%"},
                                             {"fill_multiline", multiline},
                                             {"sparse_infill_strategy", strategy},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");
    REQUIRE(sharp.point_count > 0);
    if (non_crossing) {
        CHECK(smooth.point_count > sharp.point_count);
        CHECK(smooth.sharp_turns < sharp.sharp_turns);
        CHECK(smooth.length < sharp.length);
    } else {
        // Crossing lines are straight, with no corner of their own.
        CHECK(smooth.sequence == sharp.sequence);
    }
}

// Orca #17645. EdgeSlicer: Default crosses at every line count; only Non-crossing turns back.
TEST_CASE("Sparse infill strategy makes the lines cross or turn back where they meet", "[Fill][InfillStrategy][slow]")
{
    const std::string pattern   = GENERATE("grid", "triangles", "tri-hexagon", "cubic", "quartercubic", "adaptivecubic", "supportcubic");
    const int         multiline = GENERATE(1, 2);
    const std::string strategy  = GENERATE("default", "crossing", "non_crossing");
    CAPTURE(pattern, multiline, strategy);

    Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                        {{"sparse_infill_pattern", pattern},
                                         {"sparse_infill_density", "20%"},
                                         {"fill_multiline", multiline},
                                         {"sparse_infill_strategy", strategy},
                                         // The bare pattern, without connections along the boundary.
                                         {"infill_anchor", 0},
                                         {"infill_anchor_max", 0},
                                         {"layer_height", 0.3}});

    size_t layers = 0, crossing_layers = 0;
    for (const Layer *layer : print.objects().front()->layers()) {
        Polylines printed;
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill)
                    entity->collect_polylines(printed);
        if (printed.empty())
            continue;
        ++layers;
        if (!get_intersections(to_lines(printed)).empty())
            ++crossing_layers;
    }
    REQUIRE(layers > 0);
    if (strategy == "non_crossing")
        CHECK(crossing_layers == 0);
    else
        CHECK(crossing_layers > 0);
}

TEST_CASE("Sparse infill strategy leaves the patterns without one unchanged", "[Fill][InfillStrategy]")
{
    const std::string pattern   = GENERATE("gyroid", "honeycomb");
    const int         multiline = GENERATE(1, 2);
    CAPTURE(pattern, multiline);
    auto shape_for = [&pattern, multiline](const std::string &strategy) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", pattern},
                                             {"sparse_infill_density", "20%"},
                                             {"fill_multiline", multiline},
                                             {"sparse_infill_strategy", strategy},
                                             {"layer_height", 0.3}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape reference = shape_for("default");
    REQUIRE(reference.point_count > 0);
    CHECK(shape_for("crossing").sequence == reference.sequence);
    CHECK(shape_for("non_crossing").sequence == reference.sequence);
}

// EdgeSlicer: the Default strategy is EdgeSlicer's infill from before the setting existed, so a project without the
// key and one with it on Default print the same G-code. Crossing prints the same as Default except on the octree
// patterns with more than one line, where it takes upstream's parallel copies instead of our multiline walls.
static std::string infill_strategy_gcode(const std::string &pattern, int multiline, const char *strategy)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "20%"},
                                   {"fill_multiline", multiline},
                                   {"layer_height", 0.3}});
    if (strategy)
        config.set_deserialize_strict({{"sparse_infill_strategy", strategy}});
    else
        config.erase("sparse_infill_strategy");
    const std::string gcode = Slic3r::Test::slice({Slic3r::make_cube(20, 20, 20)}, config);
    // Without the comments, which list the settings.
    std::istringstream in(gcode);
    std::string        out, line;
    while (std::getline(in, line))
        if (const std::string moves = line.substr(0, line.find(';')); !moves.empty())
            out += moves + '\n';
    return out;
}

// Identity of Default with the G-code of before the setting is checked by the G-code gate, not here:
// init_print starts from the full default config, so a missing key is the same as "default".
TEST_CASE("Sparse infill strategy Crossing differs from Default only for the octree patterns with multiline", "[Fill][InfillStrategy][EdgeInfillStrategy][slow]")
{
    const std::string pattern   = GENERATE("grid", "triangles", "tri-hexagon", "cubic", "quartercubic", "adaptivecubic", "supportcubic");
    const int         multiline = GENERATE(1, 2, 3);
    CAPTURE(pattern, multiline);

    const std::string by_default  = infill_strategy_gcode(pattern, multiline, "default");
    REQUIRE(!by_default.empty());
    const std::string crossing = infill_strategy_gcode(pattern, multiline, "crossing");
    if ((pattern == "adaptivecubic" || pattern == "supportcubic") && multiline > 1)
        CHECK(crossing != by_default);
    else
        CHECK(crossing == by_default);
    CHECK(infill_strategy_gcode(pattern, multiline, "non_crossing") != by_default);
}

TEST_CASE("Sparse infill strategy Default is crossing and not smoothable", "[Fill][InfillStrategy][EdgeInfillStrategy]")
{
    for (const InfillPattern pattern : { ipGrid, ipTriangles, ipStars, ipCubic, ipQuarterCubic, ipAdaptiveCubic, ipSupportCubic }) {
        CAPTURE(int(pattern));
        CHECK(has_infill_strategy(pattern));
        for (const int multiline : { 1, 2, 3, 5 }) {
            CAPTURE(multiline);
            CHECK_FALSE(is_non_crossing_strategy(InfillStrategy::Default, multiline));
            CHECK_FALSE(is_non_crossing_strategy(InfillStrategy::Crossing, multiline));
            CHECK(is_non_crossing_strategy(InfillStrategy::NonCrossing, multiline));
            CHECK_FALSE(is_smoothable_infill_pattern(pattern, multiline, InfillStrategy::Default));
            CHECK_FALSE(is_smoothable_infill_pattern(pattern, multiline, InfillStrategy::Crossing));
        }
    }
    CHECK_FALSE(has_infill_strategy(ipGyroid));
    CHECK_FALSE(has_infill_strategy(ipHoneycomb));
    CHECK_FALSE(has_infill_strategy(ipRectilinear));
    // The setting defaults to Default.
    const DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    CHECK(config.opt_enum<InfillStrategy>("sparse_infill_strategy") == InfillStrategy::Default);
}

TEST_CASE("3D honeycomb infill rounds its octahedral waves with the smooth factor", "[Fill][Smoothing]")
{
    auto shape_for = [](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "3dhoneycomb"},
                                             {"sparse_infill_density", "20%"},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");

    REQUIRE(sharp.point_count > 0);
    REQUIRE(smooth.point_count > sharp.point_count);
    REQUIRE(smooth.sharp_turns < sharp.sharp_turns);
    REQUIRE(smooth.length < sharp.length);
}

TEST_CASE("Smoothed concentric infill stays inside the fill region", "[Fill][Smoothing][Regression]")
{
    // The concentric loops are offsets of the fill region and are never clipped to it, so a corner
    // rounded across its boundary ends up in a hole or over a wall. Rounding cuts toward the inside of
    // the turn, which leaves the region at every corner of a hole, and in a region thinner than the
    // curve even at a corner turning inwards.
    const bool  thin_region = GENERATE(false, true);
    ExPolygon   region;
    if (thin_region) {
        // An L of two 1.2mm wide arms: cutting the corner they meet at crosses both of them.
        region = ExPolygon{ Slic3r::Points{
            Point::new_scale(0., 0.), Point::new_scale(20., 0.), Point::new_scale(20., 1.2),
            Point::new_scale(1.2, 1.2), Point::new_scale(1.2, 20.), Point::new_scale(0., 20.) } };
    } else {
        region = ExPolygon{ Slic3r::Points{ Point::new_scale(0., 0.), Point::new_scale(50., 0.),
                                            Point::new_scale(50., 50.), Point::new_scale(0., 50.) },
                            Slic3r::Points{ Point::new_scale(30., 20.), Point::new_scale(30., 30.),
                                            Point::new_scale(20., 30.), Point::new_scale(20., 20.) } };
    }
    CAPTURE(thin_region);

    auto fill = [&region](double smooth_factor) {
        std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("concentric"));
        filler->spacing = 0.45;

        FillParams params;
        params.density       = 0.1f;
        params.dont_adjust   = true;
        params.smooth_factor = smooth_factor;

        Slic3r::Surface surface(stInternal, region);
        return filler->fill_surface(&surface, params);
    };
    auto point_count = [](const Slic3r::Polylines &polylines) {
        return std::accumulate(polylines.begin(), polylines.end(), size_t(0),
                               [](size_t count, const Polyline &polyline) { return count + polyline.size(); });
    };

    const Slic3r::Polylines sharp  = fill(0.);
    const Slic3r::Polylines smooth = fill(1.);
    REQUIRE(!sharp.empty());

    // Nothing leaves the fill region, which the unrounded loops already touch from the inside.
    const ExPolygons bounds = offset_ex(region, float(SCALED_EPSILON));
    REQUIRE(diff_pl(sharp, bounds).empty());
    REQUIRE(diff_pl(smooth, bounds).empty());
    // The corners that the region has room for are still rounded.
    if (!thin_region)
        REQUIRE(point_count(smooth) > point_count(sharp));
}

TEST_CASE("Smoothing multiline lightning infill keeps its outlines connected", "[Fill][Smoothing][Regression]")
{
    // With more than one line per infill wall, the branches are printed as outlines drawn around them,
    // and the outlines of branches that run close to each other merge into one. Rounding the branches
    // before those outlines are built moves them apart, which breaks the merged outlines up into
    // separate loops - many more of them, each needing its own travel move.
    // EdgeSlicer: our multiline lines are the branch with every vertex moved sideways, not Clipper
    // outlines, and a curve tighter than that move folds the inner line into a cusp. Such cusps made up
    // for the rounded turns on macOS (993 sharp turns either way), so they are counted on their own.
    // Moving the branches also moves where they are clipped to the region, which adds or removes the odd
    // path or hairpin whatever the platform's lightning trees look like, so both counts get some slack:
    // a broken up outline or a folded inner line adds them by the dozen.
    auto shape_for = [](const std::string &smooth_factor) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "lightning"},
                                             {"sparse_infill_density", "50%"},
                                             {"fill_multiline", 2},
                                             {"sparse_infill_smooth_factor", smooth_factor},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };

    const SparseInfillShape sharp  = shape_for("0%");
    const SparseInfillShape smooth = shape_for("100%");

    REQUIRE(sharp.path_count > 0);
    CAPTURE(sharp.path_count, smooth.path_count);
    REQUIRE(smooth.path_count <= sharp.path_count + sharp.path_count / 100);
    // The outlines are still rounded.
    REQUIRE(smooth.point_count > sharp.point_count);
    CAPTURE(sharp.sharp_turns, smooth.sharp_turns, sharp.reversals, smooth.reversals);
    REQUIRE(smooth.reversals <= sharp.reversals + sharp.reversals / 3);
    REQUIRE(smooth.sharp_turns < sharp.sharp_turns);
}

// OrcaSlicer #12541: 3D Honeycomb rewrite with optional filled octahedron tops (infill_complete_top).
TEST_CASE("3D honeycomb fills its octahedron tops only when asked", "[Fill][3DHoneycomb]")
{
    CHECK_FALSE(DynamicPrintConfig::full_print_config().opt_bool("infill_complete_top"));
    CHECK_FALSE(FillParams{}.infill_complete_top);

    auto shape_for = [](bool tops) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print,
                                            {{"sparse_infill_pattern", "3dhoneycomb"},
                                             {"sparse_infill_density", "15%"},
                                             {"infill_complete_top", tops},
                                             {"layer_height", 0.2}});
        return sparse_infill_shape(print);
    };
    const SparseInfillShape open   = shape_for(false);
    const SparseInfillShape closed = shape_for(true);
    const SparseInfillShape again  = shape_for(true);
    REQUIRE(open.point_count > 0);
    CAPTURE(open.length, closed.length);
    // The tops add dense fill on the layers where the pattern turns over, and nothing else changes.
    CHECK(closed.length > open.length);
    CHECK(closed.length < 3. * open.length);
    // Deterministic.
    CHECK(again.point_count == closed.point_count);
    CHECK(again.length == closed.length);
}

TEST_CASE("3D honeycomb fills every layer inside the surface", "[Fill][3DHoneycomb]")
{
    const Slic3r::ExPolygon square({Slic3r::Point::new_scale(0, 0), Slic3r::Point::new_scale(30, 0),
                                    Slic3r::Point::new_scale(30, 30), Slic3r::Point::new_scale(0, 30)});
    const Slic3r::ExPolygons within = Slic3r::offset_ex(square, float(SCALED_EPSILON));
    REQUIRE(within.size() == 1);
    for (const bool tops : {false, true})
        for (const int multiline : {1, 2})
            for (int layer = 1; layer <= 60; ++layer) {
                std::unique_ptr<Slic3r::Fill> filler(Slic3r::Fill::new_from_type("3dhoneycomb"));
                filler->spacing = 0.45;
                filler->z       = 0.2 * layer;
                filler->layer_id = layer;
                Slic3r::FillParams params;
                params.density             = 0.15f;
                params.dont_adjust         = true;
                params.layer_height        = 0.2;
                params.multiline           = multiline;
                params.infill_complete_top = tops;
                Slic3r::Surface surface(Slic3r::stInternal, square);
                const Slic3r::Polylines paths = filler->fill_surface(&surface, params);
                CAPTURE(tops, multiline, layer);
                REQUIRE_FALSE(paths.empty());
                for (const Slic3r::Polyline &path : paths)
                    CHECK(within.front().contains(path));
            }
}

// OrcaSlicer #16005: Adaptive TPMS.

// Length of the sparse infill of the first object over the layers with print_z in [z_min, z_max], inside clip.
static double sparse_infill_length(const Print &print, coordf_t z_min, coordf_t z_max, const Polygons &clip)
{
    Polylines polylines;
    for (const Layer *layer : print.objects().front()->layers())
        if (layer->print_z >= z_min && layer->print_z <= z_max)
            for (const LayerRegion *region : layer->regions())
                for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                    if (entity->role() == erInternalInfill)
                        entity->collect_polylines(polylines);
    return unscale<double>(total_length(intersection_pl(polylines, clip)));
}


// EdgeSlicer: upstream compares SparseInfillShape::sequence, which our helper does not have; these are
// the sparse infill paths of the first object, in print order.
static std::vector<Points> sparse_infill_sequence(const Print &print)
{
    std::vector<Points> sequence;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill) {
                    Polylines polylines;
                    entity->collect_polylines(polylines);
                    for (Polyline &polyline : polylines)
                        sequence.emplace_back(std::move(polyline.points));
                }
    return sequence;
}

static Polygons centered_square(double half)
{
    return {Polygon({Point::new_scale(-half, -half), Point::new_scale(half, -half), Point::new_scale(half, half), Point::new_scale(-half, half)})};
}

TEST_CASE("Adaptive TPMS infill thins out from the surface to the interior density", "[Fill][TpmsAdaptive][slow]")
{
    // The modes following the distance print more lines than their target where its levels meet: along the shells, or
    // where the patterns blend.
    const auto row = GENERATE(table<std::string, std::string, double>({{"tpmsd", "lobes", 0.5},
                                                                        {"tpmsfk", "lobes", 0.5},
                                                                        {"gyroid", "lobes", 0.5},
                                                                        {"gyroid", "stepped_shells", 0.6},
                                                                        {"tpmsfk", "smooth_blend", 0.6},
                                                                        {"tpmsd", "distance_warp", 0.5}}));
    const std::string pattern  = std::get<0>(row);
    const std::string mode     = std::get<1>(row);
    const double      max_core = std::get<2>(row);
    CAPTURE(pattern, mode);
    // A 60 mm cube in 0.4 mm layers, centered on the origin in XY. Its center is 30 mm from every face.
    auto slice = [&pattern](const std::string &adaptive, Print &print) {
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(60., 60., 60.)}, print,
                                            {{"sparse_infill_pattern", pattern},
                                             {"sparse_infill_density", "25%"},
                                             {"adaptive_infill_mode", adaptive},
                                             {"adaptive_infill_interior_density", "5%"},
                                             {"adaptive_infill_gradient", "linear"},
                                             {"layer_height", 0.4},
                                             {"initial_layer_print_height", 0.4}});
    };
    Print uniform, adaptive;
    slice("disabled", uniform);
    slice(mode, adaptive);

    // The middle of the cube, at most 10 mm from the center: at most 5% + 20% * 10 / 30 = 11.7% dense.
    const Polygons core = centered_square(10.);
    // Along the sides at mid height, 24 to 28 mm from the center: at least 5% + 20% * 24 / 30 = 21% dense.
    const Polygons shell = diff(centered_square(28.), centered_square(24.));
    const double core_uniform = sparse_infill_length(uniform, 25., 35., core);
    const double shell_uniform = sparse_infill_length(uniform, 25., 35., shell);
    REQUIRE(core_uniform > 0.);
    REQUIRE(shell_uniform > 0.);
    CHECK(sparse_infill_length(adaptive, 25., 35., core) < max_core * core_uniform);
    CHECK(sparse_infill_length(adaptive, 25., 35., shell) > 0.75 * shell_uniform);
}

TEST_CASE("Adaptive TPMS infill of a tall object is sparsest at its middle height", "[Fill][TpmsAdaptive]")
{
    // A 30 x 30 x 90 mm box in 0.4 mm layers: its center is 45 mm high, the middle of its core, not a column.
    Print print;
    Slic3r::Test::init_and_process_print({make_cube(30., 30., 90.)}, print,
                                        {{"sparse_infill_pattern", "tpmsd"},
                                         {"sparse_infill_density", "25%"},
                                         {"adaptive_infill_mode", "lobes"},
                                         {"adaptive_infill_interior_density", "5%"},
                                         {"adaptive_infill_gradient", "linear"},
                                         {"layer_height", 0.4},
                                         {"initial_layer_print_height", 0.4}});
    const Polygons core   = centered_square(5.);
    const double   middle = sparse_infill_length(print, 40., 50., core);
    const double   low    = sparse_infill_length(print, 10., 20., core);
    REQUIRE(low > 0.);
    CHECK(middle < 0.7 * low);
}

TEST_CASE("2D adaptive TPMS infill does not change along its axis", "[Fill][TpmsAdaptive]")
{
    // A box of 30 x 30 mm sections, 90 mm long along the axis, centered on the origin in XY.
    const std::string mode = GENERATE("normal_x", "normal_z");
    CAPTURE(mode);
    const bool   along_x = mode == "normal_x";
    auto         slice   = [&](const std::string &adaptive, Print &print) {
        Slic3r::Test::init_and_process_print({along_x ? make_cube(90., 30., 30.) : make_cube(30., 30., 90.)}, print,
                                                         {{"sparse_infill_pattern", "gyroid"},
                                                          {"sparse_infill_density", "25%"},
                                                          {"adaptive_infill_mode", adaptive},
                                                          {"adaptive_infill_interior_density", "5%"},
                                                          {"adaptive_infill_gradient", "linear"},
                                                          {"layer_height", 0.4},
                                                          {"initial_layer_print_height", 0.4}});
    };
    Print uniform, adaptive;
    slice("disabled", uniform);
    slice(mode, adaptive);

    // The core of the sections near an end and at the middle of the box, at most 5 mm from their center.
    auto rectangle = [](double x0, double x1) {
        return Polygons{Polygon({Point::new_scale(x0, -5.), Point::new_scale(x1, -5.), Point::new_scale(x1, 5.), Point::new_scale(x0, 5.)})};
    };
    auto core = [&](const Print &print, bool end) {
        return along_x ? sparse_infill_length(print, 10., 20., rectangle(end ? -40. : -5., end ? -30. : 5.)) :
                         sparse_infill_length(print, end ? 10. : 40., end ? 20. : 50., centered_square(5.));
    };
    const double end    = core(adaptive, true);
    const double middle = core(adaptive, false);
    REQUIRE(end > 0.);
    CHECK(middle > 0.8 * end);
    CHECK(middle < 1.25 * end);
    CHECK(middle < 0.7 * core(uniform, false));
}

TEST_CASE("Adaptive TPMS shells and blend keep the whole deep core of a tall object sparse", "[Fill][TpmsAdaptive]")
{
    // Distance warp grades it partly along the height, like Lobes, as its warp is centered on the middle.
    const std::string mode = GENERATE("stepped_shells", "smooth_blend");
    CAPTURE(mode);
    // A 30 x 30 x 90 mm box: from 15 to 75 mm high its axis is 15 mm deep, as deep as its center.
    auto slice = [](const std::string &adaptive, Print &print) {
        Slic3r::Test::init_and_process_print({make_cube(30., 30., 90.)}, print,
                                            {{"sparse_infill_pattern", "tpmsd"},
                                             {"sparse_infill_density", "25%"},
                                             {"adaptive_infill_mode", adaptive},
                                             {"adaptive_infill_interior_density", "5%"},
                                             {"adaptive_infill_gradient", "linear"},
                                             {"layer_height", 0.4},
                                             {"initial_layer_print_height", 0.4}});
    };
    Print uniform, distance;
    slice("disabled", uniform);
    slice(mode, distance);
    // At 15 to 25 mm high the axis is as sparse as at the middle, where Lobes grades it towards the bottom.
    const Polygons core        = centered_square(5.);
    const double   uniform_low = sparse_infill_length(uniform, 15., 25., core);
    const double   low         = sparse_infill_length(distance, 15., 25., core);
    const double   middle      = sparse_infill_length(distance, 40., 50., core);
    CAPTURE(uniform_low, low, middle);
    REQUIRE(middle > 0.);
    CHECK(low < 0.7 * uniform_low);
    CHECK(low < 1.25 * middle);
}

TEST_CASE("Adaptive TPMS infill is sparse at the center of both of two united spheres", "[Fill][TpmsAdaptive]")
{
    // Two spheres of 20 mm, their centers 32 mm apart at 20 mm high: centered on the origin, they are at x = -16 and 16.
    TriangleMesh spheres = make_sphere(20., 2. * PI / 90.);
    spheres.translate(-16.f, 0.f, 20.f);
    TriangleMesh second = make_sphere(20., 2. * PI / 90.);
    second.translate(16.f, 0.f, 20.f);
    spheres.merge(second);
    auto slice = [&spheres](const std::string &adaptive, Print &print) {
        Slic3r::Test::init_and_process_print({TriangleMesh(spheres)}, print,
                                            {{"sparse_infill_pattern", "gyroid"},
                                             {"sparse_infill_density", "25%"},
                                             {"adaptive_infill_mode", adaptive},
                                             {"adaptive_infill_interior_density", "5%"},
                                             {"adaptive_infill_gradient", "linear"},
                                             {"layer_height", 0.4},
                                             {"initial_layer_print_height", 0.4}});
    };
    Print uniform, adaptive;
    slice("disabled", uniform);
    slice("lobes", adaptive);
    // Within 5 mm of either center: at most 5% + 20% * 7.1 / 20 = 12.1% dense, where one center for both
    // would leave the other sphere at more than 60% of the uniform density.
    for (const double x : {-16., 16.}) {
        CAPTURE(x);
        Polygons core = centered_square(5.);
        for (Polygon &square : core)
            square.translate(Point::new_scale(x, 0.));
        const double core_uniform = sparse_infill_length(uniform, 18., 22., core);
        REQUIRE(core_uniform > 0.);
        CHECK(sparse_infill_length(adaptive, 18., 22., core) < 0.45 * core_uniform);
    }
}

TEST_CASE("Adaptive TPMS gradients keep the surface density deeper in the order quadratic, linear, exponential", "[Fill][TpmsAdaptive][slow]")
{
    // With a denser surface, t^2 <= t and the geometric interpolation is below the linear one at every depth.
    auto length_for = [](const std::string &gradient) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(40., 40., 40.)}, print,
                                            {{"sparse_infill_pattern", "tpmsd"},
                                             {"sparse_infill_density", "25%"},
                                             {"adaptive_infill_mode", "lobes"},
                                             {"adaptive_infill_interior_density", "5%"},
                                             {"adaptive_infill_gradient", gradient},
                                             {"layer_height", 0.4},
                                             {"initial_layer_print_height", 0.4}});
        return sparse_infill_length(print, 0., 40., centered_square(20.));
    };
    const double quadratic   = length_for("quadratic");
    const double linear      = length_for("linear");
    const double exponential = length_for("exponential");
    CHECK(quadratic > linear);
    CHECK(linear > exponential);
}

TEST_CASE("Adaptive TPMS settings leave the infill unchanged when they do not apply", "[Fill][TpmsAdaptive]")
{
    // Adaptive density turned off, or turned on for a pattern that is no TPMS.
    const auto [pattern, adaptive] = GENERATE(
        table<std::string, std::string>({{"tpmsd", "disabled"}, {"tpmsfk", "disabled"}, {"gyroid", "disabled"}, {"grid", "lobes"}, {"grid", "stepped_shells"}, {"grid", "smooth_blend"}, {"grid", "distance_warp"}, {"grid", "normal_z"}}));
    CAPTURE(pattern, adaptive);
    Print reference, tuned;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20., 20., 20.)}, reference,
                                        {{"sparse_infill_pattern", pattern}, {"sparse_infill_density", "20%"}, {"layer_height", 0.2}});
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20., 20., 20.)}, tuned,
                                        {{"sparse_infill_pattern", pattern},
                                         {"sparse_infill_density", "20%"},
                                         {"layer_height", 0.2},
                                         {"adaptive_infill_mode", adaptive},
                                         {"adaptive_infill_interior_density", "40%"},
                                         {"adaptive_infill_gradient", "exponential"}});
    const std::vector<Points> expected = sparse_infill_sequence(reference);
    REQUIRE(!expected.empty());
    CHECK(sparse_infill_sequence(tuned) == expected);
}

TEST_CASE("Adaptive gyroid infill ignores the Z-buckling optimization", "[Fill][TpmsAdaptive]")
{
    auto shape_for = [](const std::string &gyroid_optimized) {
        Print print;
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(20., 20., 20.)}, print,
                                            {{"sparse_infill_pattern", "gyroid"},
                                             {"sparse_infill_density", "10%"},
                                             {"gyroid_optimized", gyroid_optimized},
                                             {"adaptive_infill_mode", "lobes"},
                                             {"layer_height", 0.2}});
        return sparse_infill_sequence(print);
    };
    const std::vector<Points> expected = shape_for("0");
    REQUIRE(!expected.empty());
    CHECK(shape_for("1") == expected);
}

TEST_CASE("Adaptive TPMS infill of a region matches the infill of a larger region of the same object", "[Fill][TpmsAdaptive]")
{
    const InfillPattern pattern = GENERATE(ipGyroid, ipTpmsD, ipTpmsFK);
    CAPTURE(pattern);
    // An 80 x 80 x 40 mm box around both regions, which share its radial field.
    const ExPolygons box{ExPolygon(Points{Point::new_scale(60., 20.), Point::new_scale(140., 20.), Point::new_scale(140., 100.),
                                          Point::new_scale(60., 100.)})};
    std::vector<AdaptiveInfillField::Slice> slices;
    for (int i = 0; i < 200; ++i)
        slices.push_back({0.2 * i, 0.2 * (i + 1), &box});
    const AdaptiveInfillField field(slices, get_extents(box), AdaptiveInfillMode::Lobes, [] {});

    auto circle = [](double radius) {
        Polygon contour = make_circle_num_segments(scale_(radius), 120);
        contour.translate(Point::new_scale(100., 60.));
        return ExPolygon(std::move(contour));
    };
    const ExPolygon region = circle(20.);
    const ExPolygon larger = circle(30.);
    auto fill = [pattern, &field](const ExPolygon &expolygon, double z) {
        std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
        filler->spacing           = 0.45;
        filler->angle             = float(M_PI / 7.);
        filler->z                 = z;
        filler->adaptive_infill_field = &field;

        FillParams params;
        params.density                = 0.2f;
        params.adaptive_infill_mode          = AdaptiveInfillMode::Lobes;
        params.adaptive_infill_interior_density  = 0.05f;
        params.adaptive_infill_gradient = AdaptiveInfillGradient::Linear;
        params.layer_height           = 0.2;
        params.dont_adjust            = true;
        Surface surface(stInternal, expolygon);
        return filler->fill_surface(&surface, params);
    };
    // Away from the boundary of the region, where both are clipped and connected the same way.
    const Polygons inner = shrink(to_polygons(region), scale_(1.));
    auto farthest = [&inner](const Polylines &from, const Polylines &to) {
        const AABBTreeLines::LinesDistancer<Line> tree(to_lines(to));
        double distance = 0.;
        for (const Polyline &path : intersection_pl(from, inner))
            for (const Point &point : path.equally_spaced_points(scale_(0.2)))
                distance = std::max(distance, tree.distance_from_lines<false>(point));
        return unscale<double>(distance);
    };
    // Marching squares simplifies rings that start elsewhere in each region. At 15.325 mm TPMS-FK has a saddle,
    // whose lines connect one way or the other with the sampling grid.
    const double tolerance = SPARSE_INFILL_RESOLUTION + 0.01;
    for (const double z : {5.1, 12.3, 15.325, 20.1, 27.9, 34.7}) {
        CAPTURE(z);
        const Polylines paths = fill(region, z);
        REQUIRE_FALSE(paths.empty());
        const Polylines reference = fill(larger, z);
        CHECK(farthest(reference, paths) < tolerance);
        CHECK(farthest(paths, reference) < tolerance);
    }
}

// OrcaSlicer #17334, extended by #17341. [slow]: about 2,000 fills of a 60 mm square.
// EdgeSlicer: the multiline rows (#17341) pass without its join_cut_outlines(): our multiline_fill() shifts each line
// sideways instead of drawing closed Clipper outlines around it (#11435 is not in this tree), so only rings that are
// closed already (Gyroid and TPMS above) can be cut at their start, and #17334 joins those.
TEST_CASE("Infill lines do not end where the rings of the pattern start", "[Fill][Regression][slow]")
{
    // Marching squares patterns and multiline outlines are closed rings, starting anywhere along their lines.
    const auto [pattern, mode, optimized, first_multiline] = GENERATE(table<InfillPattern, AdaptiveInfillMode, bool, int>(
        {{ipGyroid, AdaptiveInfillMode::DistanceWarp, false, 1},
         {ipTpmsD, AdaptiveInfillMode::DistanceWarp, false, 1},
         {ipTpmsFK, AdaptiveInfillMode::DistanceWarp, false, 1},
         {ipTpmsFK, AdaptiveInfillMode::Disabled, false, 1},
         {ipGyroid, AdaptiveInfillMode::Disabled, true, 1},
         {ipGyroid, AdaptiveInfillMode::Disabled, false, 2},
         {ipTpmsD, AdaptiveInfillMode::Disabled, false, 2},
         {ipHoneycomb, AdaptiveInfillMode::Disabled, false, 2},
         {ipQuarterCubic, AdaptiveInfillMode::Disabled, false, 2},
         {ipLateralLattice, AdaptiveInfillMode::Disabled, false, 2},
         {ipLateralHoneycomb, AdaptiveInfillMode::Disabled, false, 2},
         {ipRectilinear, AdaptiveInfillMode::Disabled, false, 2},
         {ipAlignedRectilinear, AdaptiveInfillMode::Disabled, false, 2},
         {ipGrid, AdaptiveInfillMode::Disabled, false, 2},
         {ipTriangles, AdaptiveInfillMode::Disabled, false, 2},
         {ipStars, AdaptiveInfillMode::Disabled, false, 2},
         {ipCubic, AdaptiveInfillMode::Disabled, false, 2},
         {ipCrossHatch, AdaptiveInfillMode::Disabled, false, 2},
         {ipHilbertCurve, AdaptiveInfillMode::Disabled, false, 2}}));
    const int   multiline = GENERATE(1, 2, 3);
    const float density   = GENERATE(0.1f, 0.3f);
    const bool  with_hole = GENERATE(false, true);
    // A single line of the other patterns is not a ring, and the center line of these two may stop short of the boundary.
    if (multiline < first_multiline || (multiline == 3 && (pattern == ipCrossHatch || pattern == ipHilbertCurve)))
        return;
    // EdgeSlicer: our multiline_fill() shifts each Cross Hatch line sideways, so every copy stops short where its center
    // line does (what the multiline 3 exclusion above is for upstream). Those ends are not cut rings; check the rings only.
    const bool ends_on_wall = !(pattern == ipCrossHatch && multiline > 1);
    CAPTURE(pattern, mode, optimized, multiline, density, with_hole);

    // A 60 mm cube, filled with lines connected along the boundary of its 0.45 mm narrower section.
    const double     spacing = 0.45;
    const ExPolygons box{ExPolygon(Points{Point::new_scale(0., 0.), Point::new_scale(60., 0.), Point::new_scale(60., 60.), Point::new_scale(0., 60.)})};
    ExPolygon        region = box.front();
    if (with_hole) {
        Polygon hole = make_circle_num_segments(scale_(10.), 60);
        hole.translate(Point::new_scale(30., 30.));
        hole.reverse();
        region.holes.emplace_back(std::move(hole));
    }
    std::unique_ptr<AdaptiveInfillField> field;
    if (mode != AdaptiveInfillMode::Disabled) {
        std::vector<AdaptiveInfillField::Slice> slices;
        for (int i = 0; i < 300; ++i)
            slices.push_back({0.2 * i, 0.2 * (i + 1), &box});
        field = std::make_unique<AdaptiveInfillField>(slices, get_extents(box), AdaptiveInfillMode::DistanceWarp, [] {});
    }
    const AABBTreeLines::LinesDistancer<Line> walls(to_lines(offset_ex(region, -float(scale_(0.5 * spacing)))));
    auto on_wall = [&walls](const Point &point) { return walls.distance_from_lines<false>(point) < scale_(0.01); };
    auto runs_between_walls = [&on_wall](const Polyline &path) {
        for (size_t i = 1; i < path.size(); ++i)
            if (path.points[i - 1].distance_to(path.points[i]) > scale_(0.1) && on_wall(path.points[i - 1]) && on_wall(path.points[i]))
                return true;
        return false;
    };

    for (const double z : {5.1, 12.3, 20.1, 25.3, 28.7, 34.7, 40.1, 47.9, 54.9}) {
        CAPTURE(z);
        std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
        filler->spacing  = spacing;
        filler->angle    = float(M_PI / 4.);
        filler->z        = z;
        filler->layer_id = size_t(std::lround(z / 0.2));
        filler->adaptive_infill_field = field.get();

        FillParams params;
        params.pattern                          = pattern;
        params.density                          = density;
        params.multiline                        = multiline;
        params.gyroid_optimized                 = optimized;
        params.adaptive_infill_mode             = mode;
        params.adaptive_infill_interior_density = 0.05f;
        params.adaptive_infill_gradient         = AdaptiveInfillGradient::Linear;
        params.layer_height                     = 0.2;
        params.dont_adjust                      = true;
        Surface surface(stInternal, region);
        const Polylines paths = filler->fill_surface(&surface, params);
        REQUIRE_FALSE(paths.empty());

        for (const Polyline &path : paths)
            if (path.first_point() == path.last_point()) {
                // Not a line joined with its duplicate.
                CHECK(path.size() > 3);
                // The anchors of a line may meet on the boundary. Away from it this is an island of the pattern, unless
                // it runs along the boundary, which means a ring cut at its start.
                if (!on_wall(path.first_point()))
                    CHECK_FALSE(runs_between_walls(path));
            } else if (ends_on_wall) {
                CHECK(on_wall(path.first_point()));
                CHECK(on_wall(path.last_point()));
            }
    }
}

TEST_CASE("join_close_ends rejoins a ring cut at its first point and leaves islands alone", "[Fill][Regression]")
{
    // EdgeSlicer: the function comes from OrcaSlicer #16492 without its sparse infill call; check it on its own.
    const Polygon square{Point::new_scale(0., 0.), Point::new_scale(10., 0.), Point::new_scale(10., 10.), Point::new_scale(0., 10.)};
    // A ring starting in the middle of its bottom side, clipped by a band that cuts off its right side.
    Polyline ring;
    ring.points = {Point::new_scale(5., 0.), Point::new_scale(10., 0.), Point::new_scale(10., 10.), Point::new_scale(0., 10.),
                   Point::new_scale(0., 0.), Point::new_scale(5., 0.)};
    const Polygons band{Polygon{Point::new_scale(-1., -1.), Point::new_scale(8., -1.), Point::new_scale(8., 11.), Point::new_scale(-1., 11.)}};
    Polylines pieces = intersection_pl(Polylines{ring}, band);
    // Clipping leaves the piece before the first point apart from the one after it.
    REQUIRE(pieces.size() == 2);
    const double length_before = total_length(pieces);
    join_close_ends(pieces, SCALED_EPSILON, true);
    REQUIRE(pieces.size() == 1);
    CHECK(pieces.front().first_point() != pieces.front().last_point());
    CHECK(std::abs(pieces.front().length() - length_before) < SCALED_EPSILON);

    // An island ring away from the boundary and an open line apart from it do not change.
    Polyline island = Polyline(square.points);
    island.points.push_back(island.points.front());
    Polyline line;
    line.points = {Point::new_scale(20., 0.), Point::new_scale(30., 0.)};
    Polylines apart{island, line};
    join_close_ends(apart, SCALED_EPSILON, true);
    REQUIRE(apart.size() == 2);
    CHECK(apart[0] == island);
    CHECK(apart[1] == line);
}

TEST_CASE("Clipping the paths of a Locked Zag band keeps each cut ring in one piece", "[Fill][Regression]")
{
    // EdgeSlicer: FillLockedZag clips the finished paths of a band by its flow regions; with Gyroid, TPMS or Concentric
    // in a band, those paths include closed rings.
    const ExPolygons band{ExPolygon(Points{Point::new_scale(-1., -1.), Point::new_scale(8., -1.), Point::new_scale(8., 11.), Point::new_scale(-1., 11.)})};
    Polyline ring;
    ring.points = {Point::new_scale(5., 0.), Point::new_scale(10., 0.), Point::new_scale(10., 10.), Point::new_scale(0., 10.),
                   Point::new_scale(0., 0.), Point::new_scale(5., 0.)};
    Polyline line;
    line.points = {Point::new_scale(0., 5.), Point::new_scale(12., 5.)};

    SECTION("Without a ring it is intersection_pl()") {
        Polyline zigzag;
        zigzag.points = {Point::new_scale(0., 2.), Point::new_scale(12., 2.), Point::new_scale(12., 4.), Point::new_scale(0., 4.)};
        const Polylines paths{line, zigzag};
        CHECK(intersection_pl_rejoining_rings(paths, band) == intersection_pl(paths, band));
    }
    SECTION("A ring cut by the region boundary is one path between the two cuts") {
        const Polylines pieces = intersection_pl_rejoining_rings(Polylines{line, ring}, band);
        REQUIRE(pieces.size() == 2);
        CHECK(pieces[0] == intersection_pl(Polylines{line}, band).front());
        const Polyline &cut = pieces[1];
        // From one cut at x = 8 to the other, through the start of the ring.
        CHECK(cut.first_point() != cut.last_point());
        CHECK(std::abs(cut.first_point().x() - scale_(8.)) <= SCALED_EPSILON);
        CHECK(std::abs(cut.last_point().x() - scale_(8.)) <= SCALED_EPSILON);
        CHECK(std::abs(cut.length() - scale_(8. + 10. + 5. + 3.)) < scale_(0.01));
    }
    SECTION("A ring inside the region stays a closed ring") {
        Polyline island = ring;
        island.translate(Point::new_scale(-0.5, 0.));
        island.scale(0.5);
        const Polylines pieces = intersection_pl_rejoining_rings(Polylines{island}, band);
        REQUIRE(pieces.size() == 1);
        CHECK(pieces.front().first_point() == pieces.front().last_point());
    }
}

TEST_CASE("Adaptive TPMS anchors match the printed infill", "[Fill][TpmsAdaptive][InternalBridge]")
{
    const std::string pattern = GENERATE("tpmsd", "tpmsfk", "gyroid");
    CAPTURE(pattern);
    Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(30., 30., 30.)}, print,
                                        {{"sparse_infill_pattern", pattern},
                                         {"sparse_infill_density", "25%"},
                                         {"adaptive_infill_mode", "lobes"},
                                         {"adaptive_infill_interior_density", "5%"},
                                         {"layer_height", 0.2},
                                         {"initial_layer_print_height", 0.2},
                                         {"resolution", 0.012}});

    const Layer &layer = *print.objects().front()->get_layer(40);
    Polylines printed;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (entity->role() == erInternalInfill)
                entity->collect_polylines(printed);
    REQUIRE_FALSE(printed.empty());
    const AABBTreeLines::LinesDistancer<Line> printed_tree(to_lines(printed));

    // Exclude the perimeter connections, which anchoring and extrusion trim differently.
    const Polylines anchors = intersection_pl(layer.generate_sparse_infill_polylines_for_anchoring(nullptr, nullptr),
                                              shrink(to_polygons(layer.lslices), scale_(3.)));
    REQUIRE_FALSE(anchors.empty());
    double max_distance = 0.;
    for (const Polyline &path : anchors)
        for (const Point &point : path.equally_spaced_points(scale_(0.25)))
            max_distance = std::max(max_distance, printed_tree.distance_from_lines<false>(point));
    CHECK(unscale<double>(max_distance) <= 0.012);
}

// ---------------------------------------------------------------------------------------------------
// Orca #16274 (OD2): separated infills and per-body octrees. Catch2 v2 port of upstream's cases.
// ---------------------------------------------------------------------------------------------------

// Orca: Slices the meshes as the parts of one object, where they are, with modifiers of their own config.
// EdgeSlicer: our Test::init_print() arranges and centres the first part, so the parts are added here
// uncentred to one instance at the bed origin: the same mesh then lands at the same bed position in
// every print, which unmatched_between_prints() relies on.
static Print &slice_parts(Print &print, DynamicPrintConfig config, const std::vector<TriangleMesh> &parts,
                          const std::vector<std::pair<TriangleMesh, DynamicPrintConfig>> &modifiers = {})
{
    config.set_deserialize_strict({{"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"elefant_foot_compensation", 0},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0}});
    Model model;
    ModelObject *object = model.add_object();
    object->name = "parts.stl";
    for (const TriangleMesh &part : parts)
        object->add_volume(TriangleMesh(part), ModelVolumeType::MODEL_PART, false);
    for (const auto &[mesh, modifier_config] : modifiers)
        object->add_volume(TriangleMesh(mesh), ModelVolumeType::PARAMETER_MODIFIER, false)->config.apply(modifier_config);
    object->add_instance()->set_offset(Vec3d(0., 0., 0.)); // bed coordinates = mesh coordinates, as upstream's regions expect
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    print.process();
    return print;
}

// Orca: Two identical cubes in one mesh that never touch, so each is a body of its own.
static Print &slice_two_bodies(Print &print, const DynamicPrintConfig &config, double height)
{
    TriangleMesh mesh = make_cube(20, 20, height);
    TriangleMesh second = make_cube(20, 20, height);
    second.translate(33, 7, 0);
    mesh.merge(second);
    return slice_parts(print, config, {mesh});
}

// Orca: Counts the points sampled along both sets that the other set does not repeat.
static void count_unmatched(const Polylines &a, const Polylines &b, size_t &sampled, size_t &unmatched)
{
    const std::array<const Polylines *, 2> sets{&a, &b};
    for (size_t i = 0; i < 2; ++ i) {
        const Polylines                          &other = *sets[1 - i];
        const AABBTreeLines::LinesDistancer<Line> distancer(to_lines(other));
        for (const Polyline &path : *sets[i])
            for (const Point &point : path.equally_spaced_points(scale_(0.2))) {
                ++ sampled;
                unmatched += other.empty() || distancer.distance_from_lines<false>(point) > scale_(0.05);
            }
    }
}

static Polylines layer_paths(const Layer &layer, ExtrusionRole role)
{
    Polylines polylines;
    for (const LayerRegion *region : layer.regions())
        for (const ExtrusionEntity *entity : region->fills.flatten().entities)
            if (entity->role() == role)
                entity->collect_polylines(polylines);
    return polylines;
}

// Orca: Share of the paths of a role that the other body does not repeat around its own center.
static double unmatched_between_bodies(const Print &print, ExtrusionRole role)
{
    size_t sampled = 0, unmatched = 0;
    for (const Layer *layer : print.objects().front()->layers()) {
        REQUIRE(layer->lslices.size() == 2);
        const Polylines          polylines = layer_paths(*layer, role);
        std::array<Polylines, 2> paths;
        for (size_t body = 0; body < 2; ++ body) {
            // Orca: Exclude the links along the walls, which each body may chain differently.
            paths[body] = intersection_pl(polylines, shrink(to_polygons(layer->lslices[body]), scale_(3.)));
            for (Polyline &path : paths[body])
                path.translate(-layer->lslices_bboxes[body].center());
        }
        count_unmatched(paths[0], paths[1], sampled, unmatched);
    }
    REQUIRE(sampled > 0);
    return double(unmatched) / double(sampled);
}

// Orca: Share of the paths of a role inside a bed region that two slices of the same body do not share.
static double unmatched_between_prints(const Print &a, const Print &b, ExtrusionRole role, const Polygons &region)
{
    const PrintObject &object_a = *a.objects().front(), &object_b = *b.objects().front();
    REQUIRE(object_a.layer_count() == object_b.layer_count());
    size_t sampled = 0, unmatched = 0;
    for (size_t i = 0; i < object_a.layer_count(); ++ i) {
        std::array<Polylines, 2> paths;
        for (const PrintObject *object : {&object_a, &object_b}) {
            Polylines &out = paths[object == &object_b];
            out = layer_paths(*object->get_layer(int(i)), role);
            for (Polyline &path : out)
                path.translate(object->instances().front().shift);
            out = intersection_pl(out, region);
        }
        count_unmatched(paths[0], paths[1], sampled, unmatched);
    }
    REQUIRE(sampled > 0);
    return double(unmatched) / double(sampled);
}

TEST_CASE("Separated infill centers the sparse infill of each body on itself", "[Fill][SeparatedInfill][Regression]")
{
    const std::string pattern = GENERATE("line", "zigzag", "crosszag", "honeycomb", "3dhoneycomb", "crosshatch", "tpmsd", "tpmsfk", "gyroid");
    const bool separated = GENERATE(false, true);
    CAPTURE(pattern, separated);
    auto config = DynamicPrintConfig::full_print_config();
    // Orca: The Zig Zag patterns mirror each body about its own center.
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "20%"},
                                   {"symmetric_infill_y_axis", true},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0},
                                   {"separated_infills", separated}});
    Print print;
    const double unmatched = unmatched_between_bodies(slice_two_bodies(print, config, 2.), erInternalInfill);
    // Orca: Without separation both bodies cut one object-wide pattern at different places.
    if (separated)
        CHECK(unmatched < 0.02);
    else
        CHECK(unmatched > 0.5);
}

TEST_CASE("Solid infill preserves flow when coordinate rounding does not change spacing", "[Fill][Regression]")
{
    const InfillPattern pattern = GENERATE(ipRectilinear, ipMonotonic);
    const bool adjust = GENERATE(false, true);
    const double width = adjust ? 0.37 : 0.3;
    const Flow flow(0.4f, 0.4f, 0.4f);
    Surface surface(stInternalSolid, ExPolygon(Polygon({
        Point::new_scale(0, 0), Point::new_scale(20, 0),
        Point::new_scale(20, width), Point::new_scale(0, width)})));

    std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
    filler->set_bounding_box(BoundingBox(Point::new_scale(0, 0), Point::new_scale(20, width)));
    filler->angle = 0.f;
    // Edge has no Fill::fixed_angle; layer_id stays unset here so the angle is not alternated.
    filler->spacing = flow.spacing();
    // Let a line fit even in the region narrower than its spacing.
    filler->overlap = 0.05;
    FillParams params;
    params.density = 1.f;
    params.dont_adjust = false;
    params.extrusion_role = erSolidInfill;
    params.flow = flow;

    ExtrusionEntityCollection fills;
    REQUIRE_NOTHROW(filler->fill_surface_extrusion(&surface, params, fills.entities));
    REQUIRE_FALSE(fills.entities.empty());
    if (adjust)
        CHECK(filler->spacing > flow.spacing());
    else
        CHECK_THAT(filler->spacing, Catch::Matchers::WithinAbs(flow.spacing(), 1e-10));

    const Flow fitted = flow.with_spacing(float(filler->spacing));
    size_t paths = 0;
    for_each_extrusion_path(fills, [&paths, &fitted](const ExtrusionPath &path) {
        ++paths;
        CHECK_THAT(path.width, Catch::Matchers::WithinAbs(fitted.width(), 1e-6));
    });
    CHECK(paths > 0);
}

TEST_CASE("Separated infill centers monotonic and rectilinear bridges on each body", "[Fill][SeparatedInfill][InternalBridge][Regression]")
{
    // Orca: Bridges use the Monotonic pattern below monotonic top surfaces and Rectilinear otherwise.
    const std::string top_pattern = GENERATE("monotonicline", "rectilinear");
    const bool separated = GENERATE(false, true);
    CAPTURE(top_pattern, separated);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", "rectilinear"},
                                   {"sparse_infill_density", "15%"},
                                   {"top_surface_pattern", top_pattern},
                                   {"top_shell_layers", 4},
                                   {"bottom_shell_layers", 0},
                                   {"separated_infills", separated}});
    Print print;
    const double unmatched = unmatched_between_bodies(slice_two_bodies(print, config, 4.), erInternalBridgeInfill);
    if (separated)
        CHECK(unmatched < 0.02);
    else
        CHECK(unmatched > 0.5);
}

// Orca: Share of the infill of an off center pillar, and of the frame of four overlapping bars around it,
// that each body sliced alone does not repeat. The frame is one body of several parts that holds the pillar.
static std::pair<double, double> frame_and_pillar_unmatched(const DynamicPrintConfig &config)
{
    auto box = [](double x, double y, double size_x, double size_y) {
        TriangleMesh mesh = make_cube(size_x, size_y, 6);
        mesh.translate(float(x), float(y), 0.f);
        return mesh;
    };
    const std::vector<TriangleMesh> frame{box(0, 0, 60, 14), box(0, 46, 60, 14), box(0, 0, 14, 60), box(46, 0, 14, 60)};
    const std::vector<TriangleMesh> pillar{box(18, 20, 16, 16)};
    std::vector<TriangleMesh>       both = frame;
    both.push_back(pillar.front());
    Print print_both, print_frame, print_pillar;
    slice_parts(print_both, config, both);
    slice_parts(print_frame, config, frame);
    slice_parts(print_pillar, config, pillar);

    // Orca: Bed regions 3 mm inside the walls, away from the links along them.
    auto rect = [](double x0, double y0, double x1, double y1) {
        return Polygon({Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1)});
    };
    return {unmatched_between_prints(print_both, print_pillar, erInternalInfill, {rect(21, 23, 31, 33)}),
            unmatched_between_prints(print_both, print_frame, erInternalInfill, diff(Polygons{rect(3, 3, 57, 57)}, Polygons{rect(11, 11, 49, 49)}))};
}

TEST_CASE("Separated infill fills each body like the body sliced alone", "[Fill][SeparatedInfill][Regression]")
{
    // Orca: Hilbert Curve and the Zig Zag links follow the extent of the box, not only its center.
    const std::string pattern = GENERATE("hilbertcurve", "zigzag", "crosszag", "gyroid");
    CAPTURE(pattern);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "20%"},
                                   {"symmetric_infill_y_axis", true},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0},
                                   {"separated_infills", true}});
    const std::pair<double, double> unmatched = frame_and_pillar_unmatched(config);
    CHECK(unmatched.first < 0.02);
    CHECK(unmatched.second < 0.02);
}

TEST_CASE("Adaptive infill fills each body like the body sliced alone", "[Fill][SeparatedInfill][Regression]")
{
    const std::string pattern = GENERATE("adaptivecubic", "supportcubic");
    // Orca: Octree infill centers each body whether or not separated infills are enabled.
    const bool separated = GENERATE(false, true);
    CAPTURE(pattern, separated);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "40%"},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0},
                                   {"separated_infills", separated}});
    // Orca: The octree of the whole object is laid out from its center, which the off center pillar does not share.
    const std::pair<double, double> unmatched = frame_and_pillar_unmatched(config);
    CHECK(unmatched.first < 0.02);
    CHECK(unmatched.second < 0.02);
}

// ---------------------------------------------------------------------------------------------------
// Orca #18530: top surfaces of an object split into regions by modifiers. Catch2 v2 port of upstream's cases.
// ---------------------------------------------------------------------------------------------------

static const Layer &layer_at_print_z(const Print &print, double z)
{
    const Layer *layer = print.objects().front()->get_layer_at_printz(z, EPSILON);
    REQUIRE(layer != nullptr);
    return *layer;
}

static ExPolygons top_mask(const Layer &layer, bool from_slices = false)
{
    ExPolygons top;
    for (const LayerRegion *region : layer.regions())
        append(top, to_expolygons((from_slices ? region->slices : region->fill_surfaces).filter_by_type(stTop)));
    translate(top, layer.object()->instances().front().shift);
    return union_ex(top);
}

static double mask_difference_area(const ExPolygons &a, const ExPolygons &b)
{
    return (area(diff_ex(a, b)) + area(diff_ex(b, a))) * SCALING_FACTOR * SCALING_FACTOR;
}

// EdgeSlicer: regions of the layer that hold any slice, to prove that a modifier really splits it.
static size_t regions_with_slices(const Layer &layer)
{
    return std::count_if(layer.regions().begin(), layer.regions().end(), [](const LayerRegion *region) { return ! region->slices.empty(); });
}

// EdgeSlicer: the pieces of an area, at most twenty of them, as area and bounding box in mm.
static std::string describe_pieces(const ExPolygons &pieces)
{
    std::ostringstream out;
    out << pieces.size() << " piece(s), " << area(pieces) * SCALING_FACTOR * SCALING_FACTOR << " mm2";
    for (size_t i = 0; i < std::min<size_t>(pieces.size(), 20); ++ i) {
        const BoundingBox box = get_extents(pieces[i]);
        out << "; " << area(pieces[i]) * SCALING_FACTOR * SCALING_FACTOR << " mm2 at (" << unscale<double>(box.min.x()) << ","
            << unscale<double>(box.min.y()) << ")-(" << unscale<double>(box.max.x()) << "," << unscale<double>(box.max.y()) << "), " << pieces[i].holes.size() << " hole(s)";
    }
    return out.str();
}

// EdgeSlicer: the holes of an area as areas of their own.
static ExPolygons holes_of(const ExPolygons &areas)
{
    ExPolygons out;
    for (const ExPolygon &expoly : areas)
        for (Polygon hole : expoly.holes) {
            hole.make_counter_clockwise();
            out.emplace_back(std::move(hole));
        }
    return out;
}

// EdgeSlicer: the top surfaces of each region, classified and to be filled, and the exposed area that the
// classification of all the regions together leaves out.
static std::string describe_tops(const Layer &layer)
{
    std::ostringstream out;
    size_t id = 0;
    for (const LayerRegion *region : layer.regions()) {
        const ExPolygons classified = to_expolygons(region->slices.filter_by_type(stTop));
        const ExPolygons filled     = to_expolygons(region->fill_surfaces.filter_by_type(stTop));
        out << "region " << id ++ << ": slices " << region->slices.size() << ", top slices " << classified.size() << " ("
            << area(classified) * SCALING_FACTOR * SCALING_FACTOR << " mm2), top fill surfaces " << filled.size() << " ("
            << area(filled) * SCALING_FACTOR * SCALING_FACTOR << " mm2)\n";
    }
    if (layer.upper_layer != nullptr) {
        // top_mask() is in bed coordinates, the slices are not.
        ExPolygons exposed = diff_ex(layer.lslices, layer.upper_layer->lslices);
        translate(exposed, layer.object()->instances().front().shift);
        out << "exposed but not classified as top: " << describe_pieces(diff_ex(exposed, top_mask(layer, true)));
    }
    return out.str();
}

TEST_CASE("Top surface settings stay within their modifier region", "[Fill][Regression][orca18530]")
{
    const std::string setting = GENERATE("top_surface_expansion", "top_surface_expansion_margin", "top_surface_expansion_direction");
    CAPTURE(setting);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"top_surface_expansion", 2.}, {"top_shell_layers", 3},
                                   {"bottom_shell_layers", 3}, {"wall_loops", 2},
                                   {"top_surface_pattern", "monotonicline"}});
    TriangleMesh body = make_cube(40, 40, 3);
    // Put the same feature in each half, away from the modifier boundary.
    // The direction case needs enclosed holes; the margin case needs features
    // reaching the physical walls.
    const bool margin = setting == "top_surface_expansion_margin";
    TriangleMesh feature = make_cube(8, margin ? 40 : 16, 3);
    feature.translate(8, margin ? 0 : 12, 3);
    body.merge(feature);
    feature.translate(16, 0, 0);
    body.merge(feature);
    TriangleMesh modifier = make_cube(20, 40, 6);
    DynamicPrintConfig override_config;
    if (setting == "top_surface_expansion")
        override_config.set_deserialize_strict({{setting, 0.}});
    else if (setting == "top_surface_expansion_margin")
        override_config.set_deserialize_strict({{setting, 2.}});
    else
        override_config.set_deserialize_strict(setting, "outward");
    Print baseline, modified, control;
    slice_parts(baseline, config, {body});
    slice_parts(modified, config, {body}, {{modifier, override_config}});
    DynamicPrintConfig control_config = config;
    control_config.apply(override_config);
    slice_parts(control, control_config, {body});
    REQUIRE(regions_with_slices(layer_at_print_z(modified, 3.)) == 2);
    INFO("modified:\n" << describe_tops(layer_at_print_z(modified, 3.)));
    // Sample the covered features and include the wall-adjacent band.
    const Polygon left = spiral_rectangle(7, 0, 10, 40).contour;
    const Polygon right = spiral_rectangle(23, 0, 10, 40).contour;
    auto top = [](const Print &print, const Polygon &clip) {
        return intersection_ex(top_mask(layer_at_print_z(print, 3.)), Polygons{clip});
    };
    // Verify that both samples respond to the setting before checking isolation.
    const ExPolygons baseline_left = top(baseline, left), control_left = top(control, left);
    const ExPolygons baseline_right = top(baseline, right), control_right = top(control, right);
    REQUIRE(mask_difference_area(baseline_left, control_left) > 0.1);
    REQUIRE(mask_difference_area(baseline_right, control_right) > 0.1);
    INFO("left, missing: " << describe_pieces(diff_ex(control_left, top(modified, left))));
    INFO("left, extra: " << describe_pieces(diff_ex(top(modified, left), control_left)));
    INFO("right, missing: " << describe_pieces(diff_ex(baseline_right, top(modified, right))));
    INFO("right, extra: " << describe_pieces(diff_ex(top(modified, right), baseline_right)));
    CHECK(mask_difference_area(top(modified, left), control_left) < 0.01);
    CHECK(mask_difference_area(top(modified, right), baseline_right) < 0.01);
}

TEST_CASE("Top fill stays out of a thin modifier with no top shells", "[Fill][Regression][orca18530]")
{
    const std::string walls = GENERATE("classic", "arachne");
    const bool raised_feature = GENERATE(false, true);
    CAPTURE(walls, raised_feature);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"wall_generator", walls}, {"wall_loops", 2},
                                   {"top_shell_layers", 3}, {"top_surface_density", "100%"},
                                   {"bottom_shell_layers", 3}, {"minimum_sparse_infill_area", 0.},
                                   {"sparse_infill_density", "15%"}, {"top_surface_expansion", 0.},
                                   {"top_surface_pattern", "monotonicline"}});
    constexpr double width = 0.15;
    TriangleMesh modifier = make_cube(width, 32, 4);
    modifier.translate(15 - width / 2, -1, -0.5);
    DynamicPrintConfig no_top;
    no_top.set_deserialize_strict({{"top_shell_layers", 0}, {"top_shell_thickness", 0.}});
    TriangleMesh body = make_cube(30, 30, 3);
    if (raised_feature) {
        TriangleMesh feature = make_cube(4, 4, 2);
        feature.translate(4, 4, 3);
        body.merge(feature);
    }
    Print print;
    slice_parts(print, config, {body}, {{modifier, no_top}});
    const Layer &layer = layer_at_print_z(print, 3.);
    REQUIRE(regions_with_slices(layer) == 2);
    INFO(describe_tops(layer));
    const Polygon strip = spiral_rectangle(15 - width / 2 + EPSILON, 3, width - 2 * EPSILON, 24).contour;
    const ExPolygons top = top_mask(layer);
    REQUIRE_FALSE(top.empty());
    INFO("top in the strip: " << describe_pieces(intersection_ex(top, Polygons{strip})));
    CHECK(intersection_ex(top, Polygons{strip}).empty());
    Polylines paths = layer_paths(layer, erTopSolidInfill);
    REQUIRE_FALSE(paths.empty());
    for (Polyline &path : paths)
        path.translate(layer.object()->instances().front().shift);
    CHECK(intersection_pl(paths, Polygons{strip}).empty());
}

TEST_CASE("Disjoint top surfaces use their own narrow feature filtering width", "[Fill][Regression][orca18530]")
{
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"outer_wall_line_width", 0.4}, {"top_surface_expansion", 0.}});
    // The raised feature leaves a 0.1 mm exposed strip, wider than twice the
    // narrow region's filtering radius but narrower than twice the wide one's.
    TriangleMesh narrow = make_cube(20, 20, 3);
    TriangleMesh feature = make_cube(19.9, 16, 3);
    feature.translate(0.1, 2, 3);
    narrow.merge(feature);
    TriangleMesh wide = narrow;
    wide.translate(25, 0, 0);
    TriangleMesh modifier = make_cube(22, 22, 7);
    modifier.translate(24, -1, -0.5);
    DynamicPrintConfig wide_config;
    wide_config.set_deserialize_strict({{"outer_wall_line_width", 0.6}});
    Print print;
    slice_parts(print, config, {narrow, wide}, {{modifier, wide_config}});

    REQUIRE(regions_with_slices(layer_at_print_z(print, 3.)) == 2);
    INFO(describe_tops(layer_at_print_z(print, 3.)));
    const ExPolygons top = top_mask(layer_at_print_z(print, 3.), true);
    Polygon strip = spiral_rectangle(0.03, 4, 0.04, 12).contour;
    CHECK(area(intersection_ex(top, Polygons{strip})) * SCALING_FACTOR * SCALING_FACTOR > 0.4);
    strip.translate(Point::new_scale(25, 0));
    CHECK(intersection_ex(top, Polygons{strip}).empty());
}

TEST_CASE("An inactive modifier leaves the top fill of active regions unchanged", "[Fill][Regression][orca18530]")
{
    const bool change_solid_speed = GENERATE(false, true);
    // EdgeSlicer: upstream also slices with a spiral vase height range up the feature; Edge has no such range (Orca #14012).
    CAPTURE(change_solid_speed);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"top_shell_layers", 3}, {"bottom_shell_layers", 3},
                                   {"top_surface_expansion", 0.}, {"top_surface_pattern", "monotonicline"},
                                   {"top_layer_direction", 0.}, {"top_surface_density", "100%"},
                                   {"top_surface_line_width", 0.4},
                                   {"sparse_infill_density", "20%"}});
    TriangleMesh body = make_cube(40, 40, 3);
    TriangleMesh feature = make_cylinder(3.25, 3);
    feature.translate(20, 20, 3);
    body.merge(feature);
    // A curved shared boundary exposes the independent-offset rounding defect.
    TriangleMesh active = make_cylinder(7, 4);
    active.translate(20, 20, 0);
    TriangleMesh second_active = make_cylinder(4, 4);
    second_active.translate(30, 10, 0);
    TriangleMesh inactive = make_cube(10, 10, 1);
    inactive.translate(25, 25, 0);
    DynamicPrintConfig dense, lower;
    dense.set_deserialize_strict({{"sparse_infill_density", "60%"}});
    if (change_solid_speed)
        dense.set_deserialize_strict({{"internal_solid_infill_speed", 42.}});
    lower.set_deserialize_strict({{"top_surface_expansion", 1.}});
    Print unmodified, baseline, modified;
    slice_parts(unmodified, config, {body});
    slice_parts(baseline, config, {body}, {{active, dense}, {second_active, dense}});
    slice_parts(modified, config, {body}, {{active, dense}, {second_active, dense}, {inactive, lower}});
    std::vector<ExPolygons> masks;
    std::array<size_t, 2> reference_line_counts{};
    for (const Print *print : {&unmodified, &baseline, &modified}) {
        const Layer &layer = layer_at_print_z(*print, 3.);
        // The inactive modifier ends below this layer, and both dense ones are one region.
        CHECK(regions_with_slices(layer) == size_t(print == &unmodified ? 1 : 2));
        INFO((print == &unmodified ? "unmodified" : print == &baseline ? "baseline" : "modified") << ":\n" << describe_tops(layer));
        ExPolygons top = top_mask(layer);
        INFO("top fill: " << describe_pieces(top));
        REQUIRE(top.size() == 1);
        // Physical classification has only the raised feature's hole. Fill grouping
        // uses the standard safety offset to join independently rounded region edges.
        const ExPolygons classified = top_mask(layer, true);
        INFO("classified top: " << describe_pieces(classified));
        REQUIRE(classified.size() == 1);
        CHECK(classified.front().holes.size() == 1);
        const ExPolygons grouped = union_safety_offset_ex(top);
        INFO("grouped top fill: " << describe_pieces(grouped));
        // Cracks of the fill that the classification does not have come from the later steps.
        ExPolygons later_cracks;
        const ExPolygons classified_holes = offset_ex(holes_of(classified), float(scale_(0.01)));
        for (const ExPolygon &hole : holes_of(top))
            if (intersection_ex(offset_ex(ExPolygons{hole}, float(scale_(0.001))), classified_holes).empty())
                later_cracks.emplace_back(hole);
        INFO("holes of the classified top: " << describe_pieces(holes_of(classified)));
        INFO("holes of the top fill away from those: " << describe_pieces(later_cracks));
        REQUIRE(grouped.size() == 1);
        CHECK(grouped.front().holes.size() == 1);

        // Horizontal top lines cross the circular modifier edge in this window,
        // clear of the raised feature and all physical walls.
        Polylines paths = layer_paths(layer, erTopSolidInfill);
        for (Polyline &path : paths)
            path.translate(layer.object()->instances().front().shift);
        size_t window_id = 0;
        for (const Polygon &window : {spiral_rectangle(10, 24, 8, 2).contour, spiral_rectangle(24, 4, 12, 12).contour}) {
            const Polylines clipped = intersection_pl(paths, Polygons{window});
            REQUIRE(clipped.size() >= 3);
            if (print == &unmodified)
                reference_line_counts[window_id] = clipped.size();
            CHECK(clipped.size() == reference_line_counts[window_id++]);
            const double width = unscale<double>(get_extents(window).size().x());
            for (const Polyline &path : clipped) {
                INFO("path from (" << unscale<double>(path.points.front().x()) << "," << unscale<double>(path.points.front().y()) << ") to ("
                     << unscale<double>(path.points.back().x()) << "," << unscale<double>(path.points.back().y()) << ")");
                CHECK(std::abs(path.points.front().x() - path.points.back().x()) >= scale_(width - 0.02));
            }
        }
        masks.push_back(std::move(top));
    }
    // Both modifier configurations must retain the physical top of the original.
    for (size_t i = 1; i < masks.size(); ++i) {
        INFO((i == 1 ? "baseline" : "modified") << ", missing: " << describe_pieces(diff_ex(masks.front(), masks[i])));
        INFO((i == 1 ? "baseline" : "modified") << ", extra: " << describe_pieces(diff_ex(masks[i], masks.front())));
        CHECK(mask_difference_area(masks.front(), masks[i]) < 0.01);
    }
    CHECK(diff_ex(masks[1], masks[2], ApplySafetyOffset::Yes).empty());
    CHECK(diff_ex(masks[2], masks[1], ApplySafetyOffset::Yes).empty());
}

TEST_CASE("Adaptive infill of a modifier leaves the density of the other regions", "[Fill][Regression]")
{
    const std::string pattern = GENERATE("adaptivecubic", "supportcubic");
    CAPTURE(pattern);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", pattern},
                                   {"sparse_infill_density", "15%"},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0}});
    TriangleMesh bodies = make_cube(30, 30, 6), second = make_cube(30, 30, 6);
    second.translate(40, 0, 0);
    bodies.merge(second);
    // Orca: A denser modifier over the right half of the second body.
    TriangleMesh modifier = make_cube(20, 40, 10);
    modifier.translate(55, -5, -2);
    DynamicPrintConfig dense = config;
    dense.set_deserialize_strict({{"sparse_infill_density", "60%"}});
    // EdgeSlicer: the modifier takes the density only; a whole config would also give it the extruder and more.
    DynamicPrintConfig modifier_config;
    modifier_config.set_key_value("sparse_infill_density", dense.option("sparse_infill_density")->clone());
    Print print, print_sparse, print_dense;
    slice_parts(print, config, {bodies}, {{modifier, modifier_config}});
    slice_parts(print_sparse, config, {bodies});
    slice_parts(print_dense, dense, {bodies});

    // Orca: Bed regions 3 mm inside the walls and the modifier, away from the links along them.
    auto rect = [](double x0, double y0, double x1, double y1) {
        return Polygon({Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1)});
    };
    CHECK(unmatched_between_prints(print, print_sparse, erInternalInfill, {rect(3, 3, 27, 27), rect(43, 3, 52, 27)}) < 0.02);
    CHECK(unmatched_between_prints(print, print_dense, erInternalInfill, {rect(58, 3, 67, 27)}) < 0.02);
}

// EdgeSlicer: the connected-body pass (Orca #14674 / #16274) on the two-cube object: two bodies, each with
// the box of its own cube, and none at all while the options are off and the pattern is not an octree one.
TEST_CASE("Separated infill finds the connected bodies of an object", "[Fill][SeparatedInfill]")
{
    const bool separated = GENERATE(false, true);
    CAPTURE(separated);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", "grid"},
                                   {"sparse_infill_density", "20%"},
                                   {"separated_infills", separated}});
    Print print;
    slice_two_bodies(print, config, 2.);
    const PrintObject &object = *print.objects().front();
    if (! separated) {
        CHECK(object.separated_body_bboxes().empty());
        for (const Layer *layer : object.layers())
            CHECK(layer->lslices_separated_component_ids.empty());
        return;
    }
    REQUIRE(object.separated_body_bboxes().size() == 2);
    for (const Layer *layer : object.layers()) {
        REQUIRE(layer->lslices_separated_component_ids.size() == layer->lslices.size());
        for (size_t i = 0; i < layer->lslices.size(); ++ i) {
            const BoundingBox &body   = object.separated_body_bboxes()[layer->lslices_separated_component_ids[i]];
            const BoundingBox &island = layer->lslices_bboxes[i];
            CHECK(body.min == island.min);
            CHECK(body.max == island.max);
        }
    }
}

// EdgeSlicer: the top/bottom surface fill order (Orca #14179) keeps a forced order through the path planner.
TEST_CASE("A forced top surface fill order prints the concentric loops outward", "[Fill][FillOrder]")
{
    auto loops_for = [](const char *order) {
        auto config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"top_surface_pattern", "concentric"},
                                       {"top_surface_fill_order", order},
                                       {"wall_loops", 1},
                                       {"top_shell_layers", 1},
                                       {"sparse_infill_density", "15%"}});
        Print print;
        Model model;
        Slic3r::Test::init_print({make_cube(20, 20, 2)}, print, model, config, false);
        print.process();
        const Layer *top = print.objects().front()->layers().back();
        Polylines paths = layer_paths(*top, erTopSolidInfill);
        const Point centre = top->lslices_bboxes.front().center();
        std::vector<double> distances;
        for (const Polyline &path : paths)
            distances.push_back(unscale<double>((path.first_point() - centre).cast<double>().norm()));
        return distances;
    };
    const std::vector<double> outward = loops_for("outward");
    const std::vector<double> inward  = loops_for("inward");
    REQUIRE(outward.size() > 3);
    REQUIRE(inward.size() > 3);
    CAPTURE(outward.front(), outward.back(), inward.front(), inward.back());
    // Outward starts in the middle and ends at the walls, Inward the other way round.
    CHECK(outward.front() < outward.back());
    CHECK(inward.front() > inward.back());
}

TEST_CASE("Global fill crosses the holes of a surface in one sweep", "[Fill][Orca18282]")
{
    const double spacing = 0.45;
    const double angle   = M_PI / 7.;
    auto rectangle = [](double x0, double y0, double x1, double y1) {
        return Polygon{ Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1) };
    };
    ExPolygon region(rectangle(0., 0., 40., 30.));
    for (Polygon hole : { rectangle(6., 6., 14., 16.), rectangle(22., 10., 34., 20.) }) {
        hole.reverse();
        region.holes.emplace_back(std::move(hole));
    }

    // The lines are turned upright, so the fill advances one column at a time along X.
    auto fill = [&](const std::string &pattern, bool global_fill) {
        std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
        filler->spacing = spacing;
        filler->angle   = float(angle);
        filler->set_bounding_box(get_extents(region.contour));
        FillParams params;
        params.density     = 1.f;
        params.global_fill = global_fill;
        Surface   surface(stTop, region);
        Polylines lines = filler->fill_surface(&surface, params);
        for (Polyline &line : lines)
            line.rotate(- angle - 0.5 * M_PI);
        return lines;
    };
    auto columns_between = [&](const Polyline &from, const Polyline &to) {
        return std::lround(unscale<double>(to.first_point().x() - from.last_point().x()) / spacing);
    };
    auto goes_up = [](const Polyline &line) { return line.last_point().y() > line.first_point().y(); };

    const Polylines regions = fill("monotonicline", false);
    const Polylines sweep   = fill("monotonicline", true);

    // Monotonic line fills one side of a hole, then goes back to fill the other.
    size_t steps_back = 0;
    for (size_t i = 1; i < regions.size(); ++ i)
        steps_back += columns_between(regions[i - 1], regions[i]) < 0;
    REQUIRE(steps_back > 0);

    size_t lines_sharing_a_column = 0;
    for (size_t i = 1; i < sweep.size(); ++ i) {
        const Polyline &prev = sweep[i - 1];
        const Polyline &line = sweep[i];
        CAPTURE(i);
        const auto step = columns_between(prev, line);
        REQUIRE(step >= 0);
        REQUIRE(step <= 1);
        if (step == 0) {
            // The far side of a hole, met while crossing the surface.
            ++ lines_sharing_a_column;
            CHECK(goes_up(line) == goes_up(prev));
            CHECK((line.first_point().y() > prev.last_point().y()) == goes_up(prev));
        } else
            CHECK(goes_up(line) != goes_up(prev));
    }
    CHECK(lines_sharing_a_column > 0);

    // Only the order and the direction of the lines change.
    auto sorted_lines = [](const Polylines &lines) {
        std::vector<std::array<coord_t, 4>> out;
        for (const Polyline &line : lines) {
            const auto [low, high] = std::minmax(line.first_point(), line.last_point(), [](const Point &a, const Point &b) { return a.y() < b.y(); });
            out.push_back({ low.x(), low.y(), high.x(), high.y() });
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    CHECK(sorted_lines(sweep) == sorted_lines(regions));

    // Rectilinear lines stay joined by their turns along the contour.
    for (const char *pattern : { "rectilinear", "alignedrectilinear" }) {
        CAPTURE(pattern);
        auto steps_back = [&](const Polylines &lines) {
            coord_t furthest = lines.front().first_point().x();
            size_t  steps    = 0;
            for (const Polyline &line : lines)
                for (const Point &point : line.points) {
                    steps += point.x() < furthest - scaled<coord_t>(0.1 * spacing);
                    furthest = std::max(furthest, point.x());
                }
            return steps;
        };
        const Polylines joined = fill(pattern, true);
        REQUIRE(steps_back(fill(pattern, false)) > 0);
        CHECK(steps_back(joined) == 0);
        CHECK(joined.size() < sweep.size() / 2);
        CHECK_THAT(total_length(joined), Catch::Matchers::WithinRel(total_length(fill(pattern, false)), 0.02));
    }
}

TEST_CASE("A Bambu Studio project's Global monotonic line loads as Monotonic line with global fill", "[Config][Orca18282]")
{
    const bool top = GENERATE(true, false);
    CAPTURE(top);
    const std::string side  = top ? "top" : "bottom";
    const std::string other = top ? "bottom" : "top";

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    ConfigSubstitutionContext ctx(ForwardCompatibilitySubstitutionRule::Enable);
    REQUIRE_NOTHROW(config.set_deserialize(side + "_surface_pattern", "globalmonotonicline", ctx));
    CHECK(config.opt_enum<InfillPattern>(side + "_surface_pattern") == ipMonotonicLine);
    CHECK(config.opt_bool(side + "_surface_global_fill"));
    CHECK_FALSE(config.opt_bool(other + "_surface_global_fill"));
}

// Orca: the top surface fills of the topmost layer, which keep their order, each as its extrusions in print order.
static std::vector<std::vector<const ExtrusionEntity *>> top_surface_fills(const Print &print)
{
    std::vector<std::vector<const ExtrusionEntity *>> fills;
    for (const LayerRegion *region : print.objects().front()->layers().back()->regions())
        for (const ExtrusionEntity *entity : region->fills.entities)
            if (auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity); fill && fill->no_sort)
                if (std::any_of(fill->entities.begin(), fill->entities.end(), [](const ExtrusionEntity *ee) { return ee->role() == erTopSolidInfill; }))
                    fills.emplace_back(fill->entities.begin(), fill->entities.end());
    return fills;
}

TEST_CASE("Contour concentric fill follows the outer contour and stops at the holes", "[Fill][Orca18282]")
{
    const double spacing = 0.45;
    auto rectangle = [](double x0, double y0, double x1, double y1) {
        return ExPolygon(Polygon{ Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1) });
    };
    ExPolygon    region  = rectangle(0, 0, 30, 20);
    Polygon      hole;
    for (int i = 0; i < 64; ++ i) {
        const double angle = - 2. * PI * i / 64.; // clockwise, so it reads as a hole
        hole.points.emplace_back(Point::new_scale(11. + 4.6 * std::cos(angle), 8. + 4.6 * std::sin(angle)));
    }
    region.holes.emplace_back(hole);
    hole.reverse();

    const PrintConfig       print_config;
    const PrintObjectConfig object_config;
    const bool              variable_width = GENERATE(false, true);
    CAPTURE(variable_width);
    auto fill = [&](const std::string &pattern) {
        std::unique_ptr<Fill> filler(Fill::new_from_type(pattern));
        filler->spacing             = spacing;
        filler->loop_clipping       = scaled<coord_t>(0.04);
        filler->print_config        = &print_config;
        filler->print_object_config = &object_config;
        FillParams params;
        params.density      = 1.f;
        params.layer_height = 0.2;
        params.use_arachne  = variable_width;
        params.dont_adjust  = ! variable_width;
        const Surface surface(stTop, region);
        if (! variable_width)
            return filler->fill_surface(&surface, params);
        const ThickPolylines lines = filler->fill_surface_arachne(&surface, params);
        for (const ThickPolyline &line : lines)
            REQUIRE(line.width.size() == 2 * (line.points.size() - 1));
        return Polylines(lines.begin(), lines.end());
    };
    // Fraction of the length that runs along a side of the rectangle.
    auto along_the_sides = [](const Polylines &lines) {
        double along = 0., all = 0.;
        for (const Polyline &polyline : lines)
            for (const Line &line : polyline.lines()) {
                const Vec2d v = (line.b - line.a).cast<double>();
                all += v.norm();
                if (std::min(std::abs(v.x()), std::abs(v.y())) < 0.02 * v.norm())
                    along += v.norm();
            }
        return along / all;
    };

    CHECK(along_the_sides(fill("concentric")) < 0.9);
    const Polylines lines = fill("contourconcentric");
    CHECK(along_the_sides(lines) > 0.99);
    CHECK(intersection_pl(lines, hole).empty());

    // The hole cuts loops in pieces that reach up to it, and leaves the others whole.
    size_t ends_at_hole = 0, whole = 0;
    for (const Polyline &line : lines) {
        for (const Point &end : { line.first_point(), line.last_point() })
            ends_at_hole += unscale<double>((end - hole.point_projection(end)).cast<double>().norm()) < spacing;
        whole += unscale<double>((line.last_point() - line.first_point()).cast<double>().norm()) < 0.1;
    }
    CHECK(ends_at_hole > 10);
    CHECK(whole > 5);
}

TEST_CASE("Contour concentric top surfaces print their loops in the fill order", "[Fill][Orca18282]")
{
    // Global fill prints the loops in order too, inward.
    const auto [order, global_fill] = GENERATE(table<std::string, int>({ { "outward", 0 }, { "inward", 0 }, { "default", 1 } }));
    CAPTURE(order, global_fill);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"top_surface_pattern", "contourconcentric"},
                                   {"top_surface_fill_order", order},
                                   {"top_surface_global_fill", global_fill},
                                   {"gap_fill_target", "nowhere"},
                                   {"top_shell_layers", 3},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    Print print;
    Model model;
    // The hole cuts the inner loops, and the outer contour has a notch.
    Slic3r::Test::init_print({Slic3r::Test::TestMesh::cube_with_concave_hole}, print, model, config);
    print.process();

    const ExPolygons &slices = print.objects().front()->layers().back()->lslices;
    REQUIRE(slices.size() == 1);
    auto depth = [&slices](const Point &p) {
        return unscale<double>((p - slices.front().contour.point_projection(p)).cast<double>().norm());
    };
    const auto fills = top_surface_fills(print);
    REQUIRE(fills.size() == 1);
    REQUIRE(fills.front().size() > 10);
    for (size_t i = 1; i < fills.front().size(); ++ i) {
        const double before = depth(fills.front()[i - 1]->last_point());
        const double after  = depth(fills.front()[i]->first_point());
        CAPTURE(i, before, after);
        if (order == "outward")
            CHECK(after < before + 0.1);
        else
            CHECK(after > before - 0.1);
    }
}

TEST_CASE("Global fill prints a spiral along its path across the holes", "[Fill][Orca18282]")
{
    const std::string pattern = GENERATE("archimedeanchords", "octagramspiral");
    const bool        top     = GENERATE(true, false);
    CAPTURE(pattern, top);
    const std::string side = top ? "top" : "bottom";
    // The spiral as printed, with whether its order is kept.
    auto spiral = [&](const std::string &order, int global_fill) {
        auto config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{side + "_surface_pattern", pattern},
                                       {side + "_surface_fill_order", order},
                                       {side + "_surface_global_fill", global_fill},
                                       {"gap_fill_target", "nowhere"}});
        Print print;
        Model model;
        Slic3r::Test::init_print({Slic3r::Test::TestMesh::cube_with_hole}, print, model, config);
        print.process();
        std::vector<Points> paths;
        bool                keeps_order = true;
        for (const Layer *layer : print.objects().front()->layers())
            for (const LayerRegion *region : layer->regions())
                for (const ExtrusionEntity *entity : region->fills.entities)
                    if (auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity); fill && fill->role() == (top ? erTopSolidInfill : erBottomSurface)) {
                        keeps_order &= fill->no_sort;
                        for (const ExtrusionEntity *path : fill->entities)
                            paths.emplace_back(path->as_polyline().points);
                    }
        return std::make_pair(paths, keeps_order);
    };
    const auto global = spiral("default", 1);
    REQUIRE(global.first.size() > 1);
    CHECK(global.second);
    CHECK(global.first == spiral("outward", 0).first);
    CHECK_FALSE(spiral("default", 0).second);
}

static double travel_between(const std::vector<const ExtrusionEntity *> &extrusions)
{
    double travel = 0.;
    for (size_t i = 1; i < extrusions.size(); ++ i)
        travel += unscale<double>((extrusions[i]->first_point() - extrusions[i - 1]->last_point()).cast<double>().norm());
    return travel;
}

TEST_CASE("Monotonic line top surfaces print their gap fill next to their lines and keep the lines in order", "[Fill][GapFill]")
{
    // The slanted legs of the letter A leave gap fill along the walls where the lines end.
    auto slice_letter = [](Print &print, Model &model, const char *gap_fill_target) {
        auto config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"top_surface_pattern", "monotonicline"},
                                       {"gap_fill_target", gap_fill_target},
                                       {"filter_out_gap_fill", 0},
                                       {"top_shell_layers", 3},
                                       {"layer_height", 0.2},
                                       {"initial_layer_print_height", 0.2}});
        Slic3r::Test::init_print({Slic3r::Test::TestMesh::A}, print, model, config);
        print.process();
    };
    Print print_without, print_with;
    Model model_without, model_with;
    slice_letter(print_without, model_without, "nowhere");
    slice_letter(print_with, model_with, "topbottom");
    const auto without = top_surface_fills(print_without);
    const auto with    = top_surface_fills(print_with);
    REQUIRE(with.size() == without.size());

    auto   is_gap_fill = [](const ExtrusionEntity *ee) { return ee->role() == erGapFill; };
    size_t gap_fills = 0, gap_fills_before_a_line = 0;
    for (size_t i = 0; i < with.size(); ++ i) {
        std::vector<const ExtrusionEntity *> lines, gaps;
        std::partition_copy(with[i].begin(), with[i].end(), std::back_inserter(gaps), std::back_inserter(lines), is_gap_fill);
        const auto last_line = std::find_if_not(with[i].rbegin(), with[i].rend(), is_gap_fill);
        gap_fills += gaps.size();
        gap_fills_before_a_line += std::count_if(last_line, with[i].rend(), is_gap_fill);
        // The lines are those of the surface without gap fill, in the same order and direction.
        REQUIRE(lines.size() == without[i].size());
        for (size_t j = 0; j < lines.size(); ++ j) {
            CHECK(lines[j]->first_point() == without[i][j]->first_point());
            CHECK(lines[j]->last_point() == without[i][j]->last_point());
        }
        // Printed where they are, the gap fills travel less than printed after the last line.
        if (! gaps.empty()) {
            std::vector<const ExtrusionEntity *> appended = lines;
            appended.insert(appended.end(), gaps.begin(), gaps.end());
            CHECK(travel_between(with[i]) < travel_between(appended));
        }
    }
    REQUIRE(gap_fills > 0);
    CHECK(gap_fills_before_a_line > 0);
}

// EdgeSlicer: insert_gap_fill() turns each gap fill into extrusions on its own, so it must drop the near-duplicate
// closed gap fill loops (#375) itself, which variable_width() only does for more than one polyline at a time.
TEST_CASE("Gap fill inserted into an ordered fill prints a near-duplicate closed loop once", "[Fill][GapFill][Regression]")
{
    auto square_loop = [](double x, double y, size_t start) {
        Points corners{ Point::new_scale(x, y), Point::new_scale(x + 0.4, y), Point::new_scale(x + 0.4, y + 0.4),
                        Point::new_scale(x, y + 0.4) };
        std::rotate(corners.begin(), corners.begin() + start, corners.end());
        ThickPolyline loop;
        loop.points = corners;
        loop.points.push_back(corners.front());
        loop.width.assign((loop.points.size() - 1) * 2, scaled<double>(0.2));
        return loop;
    };
    // The same loop twice, the second one shifted by 0.01 mm and starting at another corner.
    const ThickPolylines gaps{ square_loop(5., 0.8, 0), square_loop(5.01, 0.81, 2) };
    const Flow           flow(0.45f, 0.2f, 0.4f);

    auto top_line = [&flow](double y, bool leftwards) {
        Polyline line{ Point::new_scale(0., y), Point::new_scale(10., y) };
        if (leftwards)
            line.reverse();
        auto *path = new ExtrusionPath(erTopSolidInfill, flow.mm3_per_mm(), flow.width(), flow.height());
        path->polyline = std::move(line);
        return path;
    };
    ExtrusionEntitiesPtr entities{ top_line(0., false), top_line(0.45, true), top_line(1.8, false) };
    const Points line_starts{ entities[0]->first_point(), entities[1]->first_point(), entities[2]->first_point() };

    insert_gap_fill(gaps, flow, entities);

    double gap_fill_length = 0.;
    Points lines_in_order;
    for (const ExtrusionEntity *ee : entities) {
        if (ee->role() == erGapFill)
            gap_fill_length += unscale<double>(ee->length());
        else
            lines_in_order.push_back(ee->first_point());
    }
    // One 0.4 mm square loop, not two.
    CHECK(gap_fill_length == Approx(1.6).margin(0.05));
    CHECK(lines_in_order == line_starts);
    for (ExtrusionEntity *ee : entities)
        delete ee;
}

// EdgeSlicer: variable_width() lays each part of a line as wide as the part is on average, the line's last part too.
// The last part used to be weighed by the width at the start of each of its segments, which laid the tip of a line
// narrowing to its end too wide (and the tip of one widening to its end too narrow).
TEST_CASE("Variable width lays the last part of a tapering line at its average width", "[Fill][GapFill][Regression]")
{
    // A wide first segment, then a step down and a narrowing of 0.04 mm over the last two segments: the line is cut
    // at the step, and the narrowing, under the 0.05 mm limit, is the last part.
    ThickPolyline taper;
    taper.points = { Point::new_scale(0., 0.), Point::new_scale(4., 0.), Point::new_scale(6., 0.), Point::new_scale(8., 0.) };
    taper.width  = { scaled<double>(0.4), scaled<double>(0.4), scaled<double>(0.3), scaled<double>(0.27),
                     scaled<double>(0.27), scaled<double>(0.26) };
    taper.endpoints = { true, true };
    const Flow flow(0.45f, 0.2f, 0.4f);

    ExtrusionEntitiesPtr out;
    variable_width(ThickPolylines{ taper }, erGapFill, flow, out);
    REQUIRE(out.size() == 2);
    auto *first = dynamic_cast<const ExtrusionPath *>(out.front());
    auto *last  = dynamic_cast<const ExtrusionPath *>(out.back());
    REQUIRE(first != nullptr);
    REQUIRE(last != nullptr);

    // A path's width is its gap's width plus what the rounded sides of the extrusion leave unfilled.
    const double unfilled = 0.2 * (1. - 0.25 * PI);
    CHECK(first->width - unfilled == Approx(0.4).margin(1e-4));
    // (2 x 0.285 + 2 x 0.265) / 4 = 0.275; the start widths would give (2 x 0.3 + 2 x 0.27) / 4 = 0.285.
    CHECK(last->width - unfilled == Approx(0.275).margin(1e-4));
    CHECK(last->last_point() == Point::new_scale(8., 0.));
    for (ExtrusionEntity *ee : out)
        delete ee;
}

// Orca #17223: counts the gap fills of the fills that keep their order, and those printed before an extrusion of the fill they touch.
static std::pair<size_t, size_t> gap_fills_and_those_before_an_extrusion_they_touch(const Print &print)
{
    size_t gap_fills = 0, before = 0;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.entities) {
                auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                if (fill == nullptr || ! fill->no_sort)
                    continue;
                for (size_t i = 0; i < fill->entities.size(); ++ i) {
                    if (fill->entities[i]->role() != erGapFill)
                        continue;
                    ++ gap_fills;
                    const Polygons gap = fill->entities[i]->polygons_covered_by_width(float(scale_(0.05)));
                    before += std::any_of(fill->entities.begin() + i + 1, fill->entities.end(), [&gap](const ExtrusionEntity *ee) {
                        return ee->role() != erGapFill && ! intersection(gap, ee->polygons_covered_by_width()).empty();
                    });
                }
            }
    return { gap_fills, before };
}

TEST_CASE("Gap fill of a fill that keeps its order prints after the extrusions it touches", "[Fill][GapFill]")
{
    using Slic3r::Test::TestMesh;
    const auto [pattern_key, pattern, global_fill, target] = GENERATE(table<const char *, const char *, int, const char *>({
        { "internal_solid_infill_pattern", "spiralinset", 0, "everywhere" },
        { "top_surface_pattern", "concentric", 0, "topbottom" },
        { "top_surface_pattern", "monotonic", 0, "topbottom" },
        { "top_surface_pattern", "monotonicline", 0, "topbottom" },
        { "top_surface_pattern", "monotonicline", 1, "topbottom" },
        { "top_surface_pattern", "rectilinear", 1, "topbottom" },
    }));
    // The slanted legs of the V and the hole of the cube leave gap fill next to the lines of each pattern.
    const TestMesh mesh = GENERATE(TestMesh::V, TestMesh::cube_with_hole);
    auto config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{pattern_key, pattern},
                                   {"top_surface_global_fill", global_fill},
                                   {"gap_fill_target", target},
                                   {"filter_out_gap_fill", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2}});
    Print print;
    Model model;
    Slic3r::Test::init_print({mesh}, print, model, config);
    print.process();
    const auto [gap_fills, before] = gap_fills_and_those_before_an_extrusion_they_touch(print);
    INFO(pattern << (global_fill ? " with global fill" : "") << " on " << Slic3r::Test::mesh_names.at(mesh));
    REQUIRE(gap_fills > 0);
    CHECK(before == 0);
}

// make_fills() set the link limit of straight solid fill lines from f->spacing before the spacing was given to the
// filler (it is set per expolygon further down), so it was 3 x 0 = 0, which is no limit at all. A link that follows
// the outline of the area from one fill line to the next was then laid however long it was. Along a hole whose side
// runs the way the fill does, that is a whole extra line laid along the hole's side, a quarter of a line spacing
// from the fill line beside it: here two lines 10 mm long on every solid layer whose lines run across the plate in
// the hole's direction.
TEST_CASE("Solid fill is not linked along the side of a hole beyond the link limit", "[Fill][Regression]")
{
    // A 30 x 30 x 3 mm plate, solid all through, with a 10 x 10 mm square hole in the middle; the fill runs at 0 and
    // 90 degrees, along the sides of the hole.
    indexed_triangle_set plate = its_make_cube(30., 30., 3.);
    indexed_triangle_set hole  = its_make_cube(10., 10., 3.);
    for (stl_vertex &v : hole.vertices)
        v += Vec3f(10.f, 10.f, 0.f);
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "plate_with_square_hole";
    object->add_volume(TriangleMesh(plate));
    object->add_volume(TriangleMesh(hole))->set_type(ModelVolumeType::NEGATIVE_VOLUME);
    object->add_instance();

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"nozzle_diameter", "0.4"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"top_shell_layers", "8"},
        {"bottom_shell_layers", "8"},
        {"wall_loops", "2"},
        {"solid_infill_direction", "0"},
        {"infill_direction", "0"},
    });
    Print print;
    object->ensure_on_bed();
    print.auto_assign_extruders(object);
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    const std::string gcode_out = Slic3r::Test::gcode(print);

    // The object is not arranged, so the G-code is in the mesh's coordinates: the hole spans x and y from 10 to 20 mm,
    // and the solid fill begins about 1 mm from it, inside the walls.
    double      solid_length = 0., along_hole = 0., longest_along_hole = 0.;
    std::string type;
    GCodeReader parser;
    parser.parse_buffer(gcode_out, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view comment = line.comment();
        if (comment.find("FEATURE:") != std::string_view::npos || comment.find("TYPE:") != std::string_view::npos)
            type = std::string(comment);
        if (type.find("Internal solid infill") == std::string::npos || !line.extruding(self) || std::abs(self.z() - 0.4) > 0.01)
            return;
        const double length = line.dist_XY(self);
        solid_length += length;
        const double x0 = std::min(double(self.x()), double(line.new_X(self))), x1 = std::max(double(self.x()), double(line.new_X(self)));
        const double y0 = std::min(double(self.y()), double(line.new_Y(self))), y1 = std::max(double(self.y()), double(line.new_Y(self)));
        // A move within 1.5 mm of a side of the hole, running along that side and no further than its ends.
        const bool along_x_side = x1 - x0 < 0.01 && ((x0 > 8.5 && x0 < 10.) || (x0 > 20. && x0 < 21.5)) && y0 > 9.5 && y1 < 20.5;
        const bool along_y_side = y1 - y0 < 0.01 && ((y0 > 8.5 && y0 < 10.) || (y0 > 20. && y0 < 21.5)) && x0 > 9.5 && x1 < 20.5;
        if (along_x_side || along_y_side) {
            along_hole += length;
            longest_along_hole = std::max(longest_along_hole, length);
        }
    });
    INFO("internal solid fill of the layer at z = 0.4: " << solid_length << " mm, of it along the sides of the hole " << along_hole
                                                        << " mm, the longest move there " << longest_along_hole << " mm");
    REQUIRE(solid_length > 1000.);
    // The link limit is three line spacings, 1.2 mm here.
    CHECK(longest_along_hole < 1.5);
}

// Ported from OrcaSlicer #18228 (Bambu b049b1e82b).
TEST_CASE("Infill lines ending on the same boundary point are joined without a loop around the boundary", "[Fill][Regression]")
{
    // Two lines meet the boundary of a 20 mm square at one point, like a gyroid crest touching the wall.
    const ExPolygon square(Polygon({Point::new_scale(0, 0), Point::new_scale(20, 0), Point::new_scale(20, 20), Point::new_scale(0, 20)}));
    Polylines infill{Polyline(Point::new_scale(0, 5), Point::new_scale(10, 0)), Polyline(Point::new_scale(10, 0), Point::new_scale(20, 5))};
    const double lines_length = unscale<double>(infill[0].length() + infill[1].length());

    FillParams params;
    params.density           = 0.2f;
    params.anchor_length     = 1.f;
    params.anchor_length_max = 2.f;
    Polylines out;
    Fill::connect_infill(std::move(infill), square, out, 0.4, params);

    double length = 0.;
    for (const Polyline &polyline : out)
        length += unscale<double>(polyline.length());
    // The lines and at most one anchor at each far end, not the 80 mm boundary.
    CHECK(length < lines_length + 2. * params.anchor_length + 0.1);
}

// Ported from OrcaSlicer #17388.
TEST_CASE("Random infill rotation joints give the same angles on every slice", "[Fill]")
{
    // Every 10 layers "+90~10" turns the infill to random angles within the next 90 degrees, and "+90^10" scatters
    // them around a steady turn by 90 degrees.
    const std::string template_string = GENERATE(std::string("+90~10"), std::string("+90^10"));
    CAPTURE(template_string);

    auto slice_angles = [&template_string]() {
        Print print;
        // No shells, so every layer is sparse infill rather than solid.
        Slic3r::Test::init_and_process_print({Slic3r::make_cube(10, 10, 10)}, print,
                                            {{"sparse_infill_rotate_template", template_string},
                                             {"sparse_infill_density", "40%"},
                                             {"sparse_infill_pattern", "rectilinear"},
                                             {"top_shell_layers", 0},
                                             {"bottom_shell_layers", 0},
                                             {"layer_height", 0.2}});
        return angles_per_layer(print, sparse_role);
    };

    const std::vector<int> angles = slice_angles();
    // A 10mm cube at 0.2mm layers.
    REQUIRE(angles.size() == 50);
    REQUIRE(std::count(angles.begin(), angles.end(), -1) == 0);
    // Still random rather than one angle for all layers.
    CHECK(size_t(std::count(angles.begin(), angles.end(), angles.front())) < angles.size());
    CHECK(slice_angles() == angles);
}

// Edge: the fill parameters are reused from one surface to the next, so global fill once leaked
// from a top surface to the solid infill and bridges that follow it on the same layer.
TEST_CASE("Global fill leaves the other fills of a layer as they are", "[Fill][Orca18282]")
{
    // Every fill that is not a top or bottom surface, per layer, as the points it prints in order.
    auto other_fills = [](int global_fill) {
        auto config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({{"top_surface_pattern", "monotonicline"},
                                       {"bottom_surface_pattern", "monotonicline"},
                                       {"top_surface_global_fill", global_fill},
                                       {"bottom_surface_global_fill", global_fill},
                                       {"top_shell_layers", 3},
                                       {"bottom_shell_layers", 3},
                                       {"layer_height", 0.2},
                                       {"initial_layer_print_height", 0.2}});
        Print print;
        Model model;
        // The step has layers with a top surface next to the solid infill under the taller part.
        Slic3r::Test::init_print({Slic3r::Test::TestMesh::step}, print, model, config);
        print.process();
        std::vector<std::vector<Points>> layers;
        for (const Layer *layer : print.objects().front()->layers()) {
            layers.emplace_back();
            for (const LayerRegion *region : layer->regions())
                for (const ExtrusionEntity *entity : region->fills.entities) {
                    if (entity->role() == erTopSolidInfill || entity->role() == erBottomSurface)
                        continue;
                    Points points;
                    for (const Polyline &polyline : entity->as_polylines())
                        points.insert(points.end(), polyline.points.begin(), polyline.points.end());
                    layers.back().emplace_back(std::move(points));
                }
            std::sort(layers.back().begin(), layers.back().end());
        }
        return layers;
    };
    const auto without = other_fills(0);
    const auto with    = other_fills(1);
    REQUIRE(without.size() == with.size());
    size_t fills = 0;
    for (size_t i = 0; i < with.size(); ++ i) {
        CAPTURE(i);
        CHECK(without[i] == with[i]);
        fills += with[i].size();
    }
    CHECK(fills > with.size());
}

// The Voron 2.4 "0.20mm Standard" settings that matter for a 20 mm cube's sparse infill.
static DynamicPrintConfig straight_line_infill_cube_config(const char *pattern)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"printable_area", "0x0,300x0,300x300,0x300"},
        {"nozzle_diameter", "0.4"},
        {"layer_height", 0.2},
        {"initial_layer_print_height", 0.2},
        {"wall_loops", 3},
        {"wall_generator", "arachne"},
        {"wall_sequence", "inner wall/outer wall"},
        {"precise_outer_wall", 1},
        {"detect_thin_wall", 0},
        {"line_width", 0.4},
        {"outer_wall_line_width", 0.4},
        {"inner_wall_line_width", 0.4},
        {"internal_solid_infill_line_width", 0.4},
        {"sparse_infill_line_width", 0.45},
        {"top_shell_layers", 4},
        {"top_shell_thickness", 0.8},
        {"bottom_shell_layers", 3},
        {"bottom_shell_thickness", 0},
        {"sparse_infill_pattern", pattern},
        {"sparse_infill_density", "15%"},
        {"infill_direction", 45},
        {"infill_wall_overlap", "25%"},
        {"infill_anchor", "400%"},
        {"infill_anchor_max", "20"},
        {"minimum_sparse_infill_area", 15},
    });
    return config;
}

// Number of sparse infill paths (each printed without a travel inside it) per layer of the first object.
static std::vector<size_t> sparse_infill_paths_per_layer(const Print &print)
{
    std::vector<size_t> out;
    for (const Layer *layer : print.objects().front()->layers()) {
        size_t paths = 0;
        for (const LayerRegion *region : layer->regions())
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill)
                    ++ paths;
        out.push_back(paths);
    }
    return out;
}

TEST_CASE("Sparse crosshatch infill of a cube joins its lines like the Clipper1 build", "[Fill][CrossHatch][Regression]")
{
    // Diagonal lines across a square, joined along the boundary at 400% / 20 mm anchors, make one zigzag path.
    // The joins along the boundary are all equally long; taking them greedily in an unlucky order paired two
    // walls out of step, which split a layer into two or three paths with a travel between them. The order
    // followed where the infill boundary starts; with Clipper2 every crosshatch repeat layer of the Voron cube broke
    // into three paths: 234 sparse infill paths and 1 single-path layer, against 183 and 29 on the Clipper1
    // build (main 15888540e1, gate case voron_cube).
    Print print;
    Slic3r::Test::init_and_process_print({Slic3r::make_cube(20, 20, 20)}, print, straight_line_infill_cube_config("crosshatch"));
    const std::vector<size_t> paths = sparse_infill_paths_per_layer(print);
    REQUIRE(paths.size() == 100);
    const size_t total         = std::accumulate(paths.begin(), paths.end(), size_t(0));
    const size_t single_layers = std::count(paths.begin(), paths.end(), size_t(1));
    CAPTURE(total, single_layers);
    CHECK(std::count(paths.begin(), paths.end(), size_t(0)) == 7);
    CHECK(total <= 183);
    CHECK(single_layers >= 29);
}

TEST_CASE("Connecting parallel infill lines does not depend on where the boundary starts", "[Fill][CrossHatch][Regression]")
{
    // The sparse infill of the cube above in crosshatch's rotated frame: a diamond and nine parallel lines
    // 2.93 mm apart, in the order Clipper2 returns them. Every join along the boundary is 4.145 mm long.
    const coord_t r    = 12404877;
    const coord_t step = 2930973;
    Polygon diamond({ { r, 0 }, { 0, r }, { -r, 0 }, { 0, -r } });
    Polylines lines;
    for (int i : { 0, -1, 1, -2, 2, -3, 3, -4, 4 }) {
        const coord_t x = i * step;
        const coord_t h = r - std::abs(x);
        lines.emplace_back(Point(x, -h), Point(x, h));
    }
    FillParams params;
    params.density           = 0.15f;
    params.anchor_length     = 1.8f;
    params.anchor_length_max = 20.f;
    const double spacing = 0.45;

    for (const bool reversed : { false, true })
        for (size_t start = 0; start < diamond.size(); ++ start) {
            Polygon boundary = diamond;
            std::rotate(boundary.points.begin(), boundary.points.begin() + start, boundary.points.end());
            Polylines in = lines;
            if (reversed)
                std::reverse(in.begin(), in.end());
            Polylines out;
            Fill::connect_infill(std::move(in), ExPolygon(boundary), out, spacing, params);
            CAPTURE(reversed, start);
            CHECK(out.size() == 1);
        }
}
