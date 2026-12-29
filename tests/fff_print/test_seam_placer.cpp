// OrcaSlicer #17731: with staggered_inner_seams on, place_seam can walk forever at a hairpin
// inner corner (beta_angle near 0 blows depth into millions of mm; float spacing then stalls
// `while (depth > 0)`). Edge ports the hairpin beta-angle guard and fmod(depth, lap). This
// case is the upstream geometry, on Edge's ExtrusionLoop / Catch2 v2 APIs. Without the fix it
// fails (seam ~3.5 mm from the tip) or hangs; place_seam is run with a timeout so CI cannot hang.

#include <catch2/catch.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExPolygon.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/SeamPlacer.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

struct PipelineFixture {
    Model              model;
    Print              print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();

    explicit PipelineFixture(float height = 0.2f)
    {
        auto mesh = its_make_cube(20, 20, height);
        config.set_deserialize_strict("seam_position", "back"); // Rear needs no visibility ray tracing.
        config.set_deserialize_strict("layer_height", "0.2");
        config.set_deserialize_strict("initial_layer_print_height", "0.2");
        config.set_deserialize_strict("outer_wall_line_width", "0.4");
        config.set_deserialize_strict("initial_layer_line_width", "0.4");
        config.set_deserialize_strict("wall_loops", "1");
        config.set_deserialize_strict("raft_layers", "0");
        Test::init_print({TriangleMesh(std::move(mesh))}, print, model, config);
    }

    PrintObject &prepare()
    {
        REQUIRE(print.objects().size() == 1);
        auto &object = *print.get_object(0);
        object.slice(); // Real layers/regions are sufficient: the case supplies its own perimeter loops.
        REQUIRE_FALSE(object.layers().empty());
        REQUIRE_FALSE(object.layers().front()->regions().empty());
        return object;
    }

    Points points_in_layer(const PrintObject &object, const std::vector<Vec2d> &xy) const
    {
        const auto       &volume    = *object.model_object()->volumes.front();
        const auto        minimum   = volume.mesh().bounding_box().min;
        const Transform3d transform = object.trafo_centered() * volume.get_matrix();
        Points            points;
        for (const auto &point : xy) {
            // add_volume centers the mesh; restore its local offset before applying the slicing transform.
            const Vec3d local  = minimum + Vec3d(point.x(), point.y(), 0.2);
            const Vec3d placed = transform * local;
            points.emplace_back(scale_(placed.x()), scale_(placed.y()));
        }
        return points;
    }
};

LayerRegion &clear_first_layer(PrintObject &object)
{
    Layer &layer = *object.layers().front();
    for (LayerRegion *region : layer.regions())
        region->perimeters.clear();
    return *layer.get_region(0);
}

ExtrusionLoop make_loop(Points points, ExtrusionRole role, int inset_idx)
{
    REQUIRE(points.size() >= 3);
    points.push_back(points.front());
    ExtrusionPath path(role, 0.08, 0.4f, 0.2f);
    path.polyline = Polyline(std::move(points));
    ExtrusionPaths paths;
    paths.push_back(std::move(path));
    ExtrusionLoop loop(std::move(paths));
    loop.inset_idx = inset_idx;
    return loop;
}

// The start of a wall of `run` as extrude_perimeters() places it, for every wall in order. A wall that is no loop gives (0, 0).
Points place_run(const SeamPlacer &placer, const Layer *layer, const std::vector<const ExtrusionEntity *> &run,
                 SeamPlacer::PlacedOuterWalls &placed)
{
    const std::vector<SeamPlacer::WallOrder> orders = placer.wall_orders(layer, run, placed);
    REQUIRE(orders.size() == run.size());
    Points starts;
    for (size_t i = 0; i < run.size(); ++i) {
        starts.emplace_back(0, 0);
        if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(run[i]); loop != nullptr) {
            ExtrusionLoop copy     = *loop;
            float         overhang = 0.f;
            placer.place_seam(layer, copy, Point(0, 0), overhang, orders[i]);
            starts.back() = copy.first_point();
        }
    }
    return starts;
}

Point legacy_start(const SeamPlacer &placer, const Layer *layer, const ExtrusionLoop &loop)
{
    ExtrusionLoop copy     = loop;
    float         overhang = 0.f;
    placer.place_seam(layer, copy, Point(0, 0), overhang, SeamPlacer::WallOrder{});
    return copy.first_point();
}

// Two square islands on the first layer, A at the left and B at the right, each with an outer and an inner wall.
struct TwoIslands
{
    PipelineFixture fixture;
    PrintObject    *object;
    const Layer    *layer;
    ExtrusionLoop   outer_a, inner_a, outer_b, inner_b;
    SeamPlacer      placer;

    explicit TwoIslands(bool outer_a_clockwise = false)
    {
        fixture.config.set_deserialize_strict("staggered_inner_seams", "1");
        fixture.print.apply(fixture.model, fixture.config);
        object  = &fixture.prepare();
        layer   = object->layers().front();
        outer_a = square(2, 8, erExternalPerimeter, 0);
        inner_a = square(2.4, 7.6, erPerimeter, 1);
        outer_b = square(12, 18, erExternalPerimeter, 0);
        inner_b = square(12.4, 17.6, erPerimeter, 1);
        if (outer_a_clockwise)
            outer_a.reverse();
        LayerRegion &region = clear_first_layer(*object);
        for (const auto &walls : {std::make_pair(&inner_a, &outer_a), std::make_pair(&inner_b, &outer_b)}) {
            ExtrusionEntityCollection island;
            island.append(*walls.first);
            island.append(*walls.second);
            region.perimeters.append(std::move(island));
        }
        placer.init(fixture.print, [] {});
    }

    ExtrusionLoop square(double min_x, double max_x, ExtrusionRole role, int inset_idx) const
    {
        const double min_y = 5. + (max_x - min_x < 5.5 ? 0.4 : 0.);
        const double max_y = min_y + (max_x - min_x);
        return make_loop(fixture.points_in_layer(*object, {{min_x, min_y}, {max_x, min_y}, {max_x, max_y}, {min_x, max_y}}), role, inset_idx);
    }
};

// place_seam on a worker so a hang cannot stall Catch2. Detach before FAIL: a joinable
// std::thread destructor would terminate, and an std::async future would join forever.
// The worker's state lives on the heap: after detach, FAIL unwinds this frame and the
// test, so a stack capture of done/loop/overhang would race the rest of the run.
struct PlaceSeamJob
{
    const SeamPlacer *placer;
    const Layer      *layer;
    ExtrusionLoop     loop;
    float             overhang;
    bool              by_print_order;
    std::atomic<bool> done;

    PlaceSeamJob(const SeamPlacer *placer, const Layer *layer, ExtrusionLoop loop, float overhang, bool by_print_order)
        : placer(placer), layer(layer), loop(std::move(loop)), overhang(overhang), by_print_order(by_print_order), done(false)
    {}
};

void place_seam_or_timeout(const SeamPlacer &placer, const Layer *layer, ExtrusionLoop &loop, float &overhang, bool by_print_order)
{
    auto        job    = std::make_shared<PlaceSeamJob>(&placer, layer, loop, overhang, by_print_order);
    std::thread worker([job] {
        SeamPlacer::PlacedOuterWalls placed;
        SeamPlacer::WallOrder        order;
        if (job->by_print_order)
            order.placed_outer_walls = &placed;
        job->placer->place_seam(job->layer, job->loop, Point(0, 0), job->overhang, order);
        job->done.store(true, std::memory_order_release);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!job->done.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            worker.detach();
            FAIL("place_seam hung on a hairpin inner seam");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    worker.join();
    loop     = std::move(job->loop);
    overhang = job->overhang;
}

// A wall loop of an export: its role, height and the points it goes through.
struct Wall
{
    ExtrusionRole      role;
    float              z;
    std::vector<Vec2d> points;
};

std::vector<Wall> exported_walls(const GCodeProcessorResult &result)
{
    std::vector<Wall> walls;
    bool              after_travel = true;
    Vec3f             previous     = Vec3f::Zero();
    for (const GCodeProcessorResult::MoveVertex &move : result.moves) {
        if (move.type == EMoveType::Travel)
            after_travel = true;
        else if (move.type == EMoveType::Extrude) {
            const bool is_wall = move.extrusion_role == erPerimeter || move.extrusion_role == erExternalPerimeter;
            if (is_wall && (after_travel || walls.empty() || walls.back().role != move.extrusion_role))
                walls.push_back({move.extrusion_role, move.position.z(), {previous.head<2>().cast<double>()}});
            if (is_wall)
                walls.back().points.emplace_back(move.position.head<2>().cast<double>());
            after_travel = false;
        }
        previous = move.position;
    }
    return walls;
}

// How far `to` starts ahead of `from`, counter-clockwise along round walls, in mm.
double advance_of(const Wall &from, const Wall &to)
{
    const Vec2d center = BoundingBoxf(to.points).center();
    const Vec2d a      = from.points.front() - center;
    const Vec2d b      = to.points.front() - center;
    return std::atan2(cross2(a, b), a.dot(b)) * b.norm();
}

} // namespace

TEST_CASE("Staggered inner seam stays next to a seam on a hairpin corner", "[SeamPlacer][Regression]")
{
    const bool by_print_order = GENERATE(false, true);
    CAPTURE(by_print_order);
    PipelineFixture fixture; // One layer (0.2 mm cube).
    fixture.config.set_deserialize_strict("staggered_inner_seams", "1");
    fixture.print.apply(fixture.model, fixture.config);
    PrintObject &object = fixture.prepare();
    auto        &region = clear_first_layer(object);

    // A hole with an 8 mm slit into the material, 1 nm wide at its opening: the slit tip is the hole's rearmost point
    // and turns the wall back by a hair less than 180 degrees.
    const Point tip  = fixture.points_in_layer(object, {{10, 14}}).front();
    Points      hole = fixture.points_in_layer(object, {{10, 6}, {6, 6}, {6, 4}, {14, 4}, {14, 6}});
    hole.push_back(hole.front() + Point(1, 0));
    hole.push_back(tip);
    std::reverse(hole.begin(), hole.end()); // Holes run clockwise.
    ExtrusionLoop hole_loop = make_loop(hole, erExternalPerimeter, 0);
    hole_loop.set_loop_role(elrHole);
    // The inner wall sits 0.4 mm into the material and runs around the slit.
    ExtrusionLoop inner = make_loop(fixture.points_in_layer(object, {{9.6, 6.4}, {5.6, 6.4}, {5.6, 3.6}, {14.4, 3.6},
                                                                     {14.4, 6.4}, {10.4, 6.4}, {10.4, 14.4}, {9.6, 14.4}}),
                                    erPerimeter, 1);
    std::reverse(inner.paths.front().polyline.points.begin(), inner.paths.front().polyline.points.end());
    ExtrusionEntityCollection island;
    island.append(make_loop(fixture.points_in_layer(object, {{2, 2}, {18, 2}, {18, 18}, {2, 18}}), erExternalPerimeter, 0));
    island.append(std::move(hole_loop));
    island.append(inner);
    region.perimeters.append(std::move(island));

    SeamPlacer placer;
    placer.init(fixture.print, [] {});

    // The planned seam of the hole is the slit tip, a concave corner within a float step of a full reversal.
    const auto  &layer_seams = placer.m_seam_per_object.at(&object).layers.front();
    const Vec2f  tip_xy      = unscale(tip).cast<float>();
    const auto   hole_seam   = std::find_if(layer_seams.points.begin(), layer_seams.points.end(),
        [&](const SeamPlacerImpl::SeamCandidate &candidate) {
            return candidate.perimeter.seam_index < layer_seams.points.size() &&
                   &layer_seams.points[candidate.perimeter.seam_index] == &candidate &&
                   (tip_xy - Vec2f(candidate.position.x(), candidate.position.y())).norm() < 0.01f;
        });
    REQUIRE(hole_seam != layer_seams.points.end());
    REQUIRE(hole_seam->local_ccw_angle < -3.14159f);
    REQUIRE(hole_seam->local_ccw_angle > -static_cast<float>(PI)); // Short of a full reversal: cos(angle / 2) is positive.

    ExtrusionLoop placed   = inner;
    float         overhang = 0.0f;
    place_seam_or_timeout(placer, object.layers().front(), placed, overhang, by_print_order);
    // Staggering moves the inner seam about a line width along the wall, never around the loop at random.
    CHECK_THAT((unscale(placed.first_point()) - unscale(tip)).norm(), WithinAbs(0.0, 1.0));
}

// The walk place_seam() did before Orca #18593, kept for loops with no known print order (local-Z clips, image-row walls,
// walls whose outer wall is printed by another filament). The starts were recorded from main d4023acaca, in nanometres from
// the point (10, 10) of the cube.
TEST_CASE("A staggered seam with no known print order walks as before", "[SeamPlacer][StaggeredSeams]")
{
    PipelineFixture fixture;
    fixture.config.set_deserialize_strict("staggered_inner_seams", "1");
    fixture.print.apply(fixture.model, fixture.config);
    PrintObject &object = fixture.prepare();
    LayerRegion &region = clear_first_layer(object);
    const Point  origin = fixture.points_in_layer(object, {{10, 10}}).front();

    auto ring = [&](double radius, ExtrusionRole role, int inset_idx) {
        std::vector<Vec2d> xy;
        for (int i = 0; i < 36; ++i)
            xy.emplace_back(10. + radius * std::cos(i * PI / 18. + 0.05), 10. + radius * std::sin(i * PI / 18. + 0.05));
        return make_loop(fixture.points_in_layer(object, xy), role, inset_idx);
    };
    ExtrusionEntityCollection island;
    island.append(ring(8., erExternalPerimeter, 0));
    region.perimeters.append(std::move(island));
    SeamPlacer placer;
    placer.init(fixture.print, [] {});

    std::vector<Point> starts;
    for (double radius : {7.6, 7.2})
        for (bool clockwise : {false, true}) {
            ExtrusionLoop inner = ring(radius, erPerimeter, 1);
            if (clockwise)
                inner.reverse();
            starts.emplace_back(legacy_start(placer, object.layers().front(), inner) - origin);
        }
    const std::vector<Point> recorded{ Point(-776079, 7535767), Point(19880, 7575598), Point(-918087, 7113889), Point(203296, 7170005) };
    for (size_t i = 0; i < starts.size(); ++i) {
        CAPTURE(i, starts[i].x(), starts[i].y());
        // Two nanometres of play for the float rounding of another compiler.
        CHECK(std::abs(starts[i].x() - recorded[i].x()) <= 2);
        CHECK(std::abs(starts[i].y() - recorded[i].y()) <= 2);
    }
}

TEST_CASE("Staggered inner seams advance in the print direction for every wall order", "[SeamPlacer][StaggeredSeams]")
{
    const std::string wall_generator   = GENERATE(as<std::string>{}, "classic", "arachne");
    const std::string wall_sequence    = GENERATE(as<std::string>{}, "inner wall/outer wall", "outer wall/inner wall", "inner-outer-inner wall");
    const std::string wall_direction   = GENERATE(as<std::string>{}, "auto", "ccw", "cw");
    const std::string reverse_internal = GENERATE(as<std::string>{}, "0", "1");
    CAPTURE(wall_generator, wall_sequence, wall_direction, reverse_internal);

    Model              model;
    Print              print;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"seam_position", "back"}, {"staggered_inner_seams", "1"}, {"wall_loops", "3"},
                                   {"wall_generator", wall_generator}, {"wall_sequence", wall_sequence},
                                   {"wall_direction", wall_direction}, {"overhang_reverse", reverse_internal},
                                   {"overhang_reverse_internal_only", reverse_internal}, {"overhang_reverse_threshold", "0"}});
    Test::init_print({TriangleMesh(its_make_cylinder(10, 1))}, print, model, config);
    print.process();
    const PrintObject &object = *print.get_object(0);
    SeamPlacer         placer;
    placer.init(print, [] {});

    // The first layer ignores the inner-outer-inner order. Of the next two, one is reversed.
    size_t opposite_walls = 0;
    for (size_t layer_idx : {1, 2}) {
        const Layer *layer  = object.layers()[layer_idx];
        const Point  center = get_extents(layer->lslices).center();
        const ExtrusionEntityCollection walls = layer->get_region(0)->perimeters.flatten();
        REQUIRE(walls.entities.size() == 3);

        SeamPlacer::PlacedOuterWalls placed;
        const Points starts = place_run(placer, layer, {walls.entities.begin(), walls.entities.end()}, placed);
        Vec2d  previous_start     = Vec2d::Zero();
        double previous_direction = 0.;
        bool   previous_is_outer  = false;
        for (size_t i = 0; i < walls.entities.size(); ++i) {
            const auto *loop = dynamic_cast<const ExtrusionLoop *>(walls.entities[i]);
            REQUIRE(loop != nullptr);
            const Vec2d  start     = unscale(Point(starts[i] - center));
            const double direction = loop->polygon().is_counter_clockwise() ? 1. : -1.;
            const bool   is_outer  = loop->inset_idx == 0;
            if (i > 0) {
                // Moves into and out of the outer wall go its way, so the nozzle turns around on the inner walls.
                const double advance = (is_outer ? direction : previous_direction) *
                                       std::atan2(cross2(previous_start, start), previous_start.dot(start)) * 10.;
                CAPTURE(layer_idx, i, advance);
                CHECK(advance > 0.1);
                CHECK(advance < 3.);
                CHECK((direction == previous_direction || is_outer || previous_is_outer));
                opposite_walls += direction != previous_direction;
            }
            previous_start     = start;
            previous_direction = direction;
            previous_is_outer  = is_outer;
        }
    }
    // Edge: a set wall direction applies to every wall, so only "auto" lets the inner walls alone be reversed.
    CHECK((opposite_walls > 0) == (reverse_internal == "1" && wall_direction == "auto"));
}

TEST_CASE("The next wall is the one printed next in the same group", "[SeamPlacer][StaggeredSeams]")
{
    // A's outer wall runs the other way, so A's inner wall turns before it. Group B is the nearest and goes first.
    TwoIslands scene(true);
    SeamPlacer::PlacedOuterWalls placed;
    const std::vector<const ExtrusionEntity *> group_b{&scene.inner_b, &scene.outer_b};
    const std::vector<const ExtrusionEntity *> group_a{&scene.inner_a, &scene.outer_a};

    const auto orders_b = scene.placer.wall_orders(scene.layer, group_b, placed);
    CHECK(orders_b[0].next_loop == &scene.outer_b);
    CHECK(orders_b[1].next_loop == nullptr); // Not A's inner wall.
    const auto orders_a = scene.placer.wall_orders(scene.layer, group_a, placed);
    CHECK(orders_a[0].next_loop == &scene.outer_a);
    CHECK(orders_a[1].next_loop == nullptr);
    for (const auto *orders : {&orders_a, &orders_b})
        for (const SeamPlacer::WallOrder &order : *orders)
            CHECK(order.placed_outer_walls == &placed);

    const Points starts_b = place_run(scene.placer, scene.layer, group_b, placed);
    const Points starts_a = place_run(scene.placer, scene.layer, group_a, placed);
    // B: both walls run the same way, so the inner one starts behind. A: the nozzle turns, so it keeps the forward walk.
    CHECK((starts_b[0] != legacy_start(scene.placer, scene.layer, scene.inner_b)));
    CHECK((starts_a[0] == legacy_start(scene.placer, scene.layer, scene.inner_a)));
}

TEST_CASE("An inner wall whose outer wall is not printed as a loop with it keeps the forward walk", "[SeamPlacer][StaggeredSeams]")
{
    TwoIslands          scene;
    const Point         legacy = legacy_start(scene.placer, scene.layer, scene.inner_a);
    // What an image row or a local-Z clip leaves of the outer wall, and a run with another filament's outer wall missing.
    const ExtrusionPath cut_outer = scene.outer_a.paths.front();

    SeamPlacer::PlacedOuterWalls placed;
    CHECK((place_run(scene.placer, scene.layer, {&cut_outer, &scene.inner_a}, placed)[1] == legacy));
    CHECK((place_run(scene.placer, scene.layer, {&scene.inner_a, &cut_outer}, placed)[0] == legacy));
    CHECK((place_run(scene.placer, scene.layer, {&scene.inner_a}, placed)[0] == legacy));
    // Another island's whole outer wall says nothing about A.
    CHECK((place_run(scene.placer, scene.layer, {&scene.inner_a, &scene.outer_b}, placed)[0] == legacy));
    CHECK(placed.size() == 1);
    // With its outer wall printed as a loop after it, the seam goes behind.
    placed.clear();
    CHECK((place_run(scene.placer, scene.layer, {&scene.inner_a, &scene.outer_a}, placed)[0] != legacy));
    // An outer wall printed by an earlier group counts as printed.
    placed.clear();
    place_run(scene.placer, scene.layer, {&scene.outer_a}, placed);
    CHECK(scene.placer.wall_orders(scene.layer, {&scene.inner_a}, placed)[0].placed_outer_walls == &placed);
    CHECK((place_run(scene.placer, scene.layer, {&scene.inner_a}, placed)[0] == legacy));
}

TEST_CASE("A wall loop is an outer wall by its inset index or an outer wall path", "[SeamPlacer][StaggeredSeams]")
{
    PipelineFixture fixture;
    PrintObject    &object = fixture.prepare();
    const Points    square = fixture.points_in_layer(object, {{2, 2}, {18, 2}, {18, 18}, {2, 18}});
    // A loop over air or over support has no outer wall path.
    CHECK(is_outer_wall(make_loop(square, erOverhangPerimeter, 0)));
    CHECK(is_outer_wall(make_loop(square, erOverSupportPerimeter, 0)));
    // A closed thin wall has no inset index.
    CHECK(is_outer_wall(make_loop(square, erExternalPerimeter, -1)));
    CHECK_FALSE(is_outer_wall(make_loop(square, erPerimeter, 1)));
    CHECK_FALSE(is_outer_wall(make_loop(square, erOverhangPerimeter, 1)));
    CHECK_FALSE(is_outer_wall(make_loop(square, erOverSupportPerimeter, 1)));
}

TEST_CASE("Exported inner walls start behind the outer wall printed after them, in every wall group", "[SeamPlacer][StaggeredSeams]")
{
    // Two modifiers inside one part give their region two wall groups on one island; G-code goes to the nearest first.
    Model        model;
    ModelObject *part = model.add_object();
    part->add_volume(make_cube(40, 20, 2));
    for (double x : {3., 25.}) {
        TriangleMesh mesh = make_cylinder(6, 2);
        mesh.translate(float(x + 6.), 10.f, 0.f);
        ModelVolume *modifier = part->add_volume(std::move(mesh));
        modifier->set_type(ModelVolumeType::PARAMETER_MODIFIER);
        // Any wall setting keeps the modifiers' walls apart from the walls around them.
        modifier->config.set_key_value("detect_thin_wall", new ConfigOptionBool(true));
    }
    part->add_instance();
    part->ensure_on_bed();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"seam_position", "back"}, {"staggered_inner_seams", "1"}, {"wall_loops", "2"},
                                   {"wall_sequence", "inner wall/outer wall"}, {"wall_generator", "classic"},
                                   {"detect_overhang_wall", "0"}, {"detect_thin_wall", "0"}, {"skirt_loops", "0"}, {"brim_type", "no_brim"},
                                   {"seam_slope_type", "none"}, {"seam_gap", "0"}});
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    // Store the groups the other way round on every second layer. The nozzle comes from the same side on each layer, so
    // the print order stays, and is not the stored one on half of them.
    size_t swapped_layers = 0;
    for (size_t i = 1; i < print.get_object(0)->layers().size(); i += 2)
        for (LayerRegion *region : print.get_object(0)->layers()[i]->regions())
            if (region->perimeters.entities.size() == 2) {
                std::reverse(region->perimeters.entities.begin(), region->perimeters.entities.end());
                ++swapped_layers;
            }
    REQUIRE(swapped_layers == print.get_object(0)->layer_count() / 2);
    GCodeProcessorResult result;
    Test::gcode(print, result);

    const std::vector<Wall> walls = exported_walls(result);

    // The modifiers' walls are round: the inner wall right before its outer wall starts behind it, both counter-clockwise.
    size_t             round_pairs = 0;
    std::vector<double> centers_x;
    for (size_t i = 0; i + 1 < walls.size(); ++i) {
        const Wall &inner = walls[i];
        const Wall &outer = walls[i + 1];
        if (inner.role != erPerimeter || outer.role != erExternalPerimeter || outer.points.size() < 20)
            continue;
        BoundingBoxf  bbox(outer.points);
        const Vec2d   size = bbox.size();
        if (std::abs(size.x() - size.y()) > 0.5 || size.x() > 12.)
            continue;
        const Vec2d center = bbox.center();
        const double advance = advance_of(inner, outer);
        CAPTURE(i, advance);
        CHECK(advance > 0.1);
        CHECK(advance < 3.);
        ++round_pairs;
        centers_x.push_back(center.x());
    }
    REQUIRE(round_pairs == 2 * print.objects().front()->layer_count());
    size_t left_first = 0;
    for (size_t i = 0; i < centers_x.size(); i += 2)
        left_first += centers_x[i] < centers_x[i + 1];
    CHECK((left_first == 0 || left_first == centers_x.size() / 2));
}

TEST_CASE("Exported inner walls start ahead of an outer wall printed at another time", "[SeamPlacer][StaggeredSeams]")
{
    // The outer wall has a filament of its own, or the inner wall waits for the infill. Neither is printed next to the other.
    const bool own_filament = GENERATE(true, false);
    CAPTURE(own_filament);
    Model        model;
    ModelObject *part = model.add_object();
    part->add_volume(make_cylinder(10, 1));
    part->add_instance();
    part->ensure_on_bed();
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.set_deserialize_strict({{"seam_position", "back"}, {"staggered_inner_seams", "1"}, {"wall_loops", "2"},
                                   {"wall_sequence", "outer wall/inner wall"}, {"wall_generator", "classic"},
                                   {"detect_overhang_wall", "0"}, {"skirt_loops", "0"}, {"brim_type", "no_brim"},
                                   {"seam_slope_type", "none"}, {"seam_gap", "0"}, {"enable_prime_tower", "0"},
                                   {"single_extruder_multi_material", "1"}});
    if (own_filament) {
        part->config.set("wall_filament", 1);
        part->config.set("outer_wall_filament", 2);
    }
    Print print;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    const PrintObject &object = *print.objects().front();
    size_t             held_back = 0;
    if (!own_filament)
        for (const Layer *layer : object.layers())
            for (const LayerRegion *region : layer->regions())
                for (ExtrusionEntity *island : region->perimeters.entities)
                    for (ExtrusionEntity *wall : static_cast<ExtrusionEntityCollection *>(island)->entities)
                        if (wall->is_loop() && wall->inset_idx == 1) {
                            static_cast<ExtrusionLoop *>(wall)->print_after_infill = true;
                            ++held_back;
                        }
    CHECK(held_back == (own_filament ? 0 : object.layer_count()));
    GCodeProcessorResult result;
    Test::gcode(print, result);

    const std::vector<Wall> walls = exported_walls(result);
    size_t                  pairs = 0;
    for (const Wall &outer : walls)
        for (const Wall &inner : walls)
            if (outer.role == erExternalPerimeter && inner.role == erPerimeter && std::abs(outer.z - inner.z) < 0.01f) {
                const double advance = advance_of(outer, inner);
                CAPTURE(outer.z, advance);
                CHECK(advance > 0.1);
                CHECK(advance < 3.);
                ++pairs;
            }
    CHECK(pairs == object.layer_count());
}
