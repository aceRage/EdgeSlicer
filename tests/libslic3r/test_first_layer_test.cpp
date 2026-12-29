// EDGE: Calibration > First layer (FirstLayerTest): how far a square may go, the plan, the grid on the bed, the labels and
// notches, the list of tests in the data folder and what "Save result" writes. The G-code is in fff_print.
#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/FirstLayerTest.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/calib.hpp"

#include <boost/filesystem.hpp>

#include <cmath>
#include <string>
#include <vector>

namespace fs = boost::filesystem;
using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Rule = FirstLayerTestLimits::Rule;

namespace {

Pointfs bed(double x, double y) { return { { 0., 0. }, { x, 0. }, { x, y }, { 0., y } }; }

FirstLayerTestSetup setup(double layer_height = 0.2, double nozzle = 0.4)
{
    FirstLayerTestSetup s;
    s.layer_height    = layer_height;
    s.nozzle_diameter = nozzle;
    return s;
}

FirstLayerTest plan(const FirstLayerTestSetup &s, FirstLayerTestRange z, FirstLayerTestRange flow = { 0.9, 1.1, 0.05 })
{
    return plan_first_layer_test(s, z, flow, ipMonotonic, 1);
}

// Corners of a square's outline that point into it: two per notch.
int notch_count(const ExPolygon &outline)
{
    int           reflex = 0;
    const Points &p      = outline.contour.points;
    for (size_t i = 0; i < p.size(); ++i) {
        const Vec2d a = (p[i] - p[(i + p.size() - 1) % p.size()]).cast<double>();
        const Vec2d b = (p[(i + 1) % p.size()] - p[i]).cast<double>();
        reflex += a.x() * b.y() - a.y() * b.x() < 0. ? 1 : 0;
    }
    return reflex / 2;
}

} // namespace

TEST_CASE("First layer test: the lowest Z offset allowed", "[FirstLayerTest]")
{
    SECTION("40 % of the layer height") {
        const FirstLayerTestLimits l = first_layer_test_limits(0.2, 0., 0.8);
        CHECK_THAT(l.dz_min, WithinAbs(-0.08, 1e-9));
        CHECK(l.rule == Rule::LayerShare);
    }
    SECTION("0.10 mm on a thick first layer") {
        const FirstLayerTestLimits l = first_layer_test_limits(0.5, 0., 0.8);
        CHECK_THAT(l.dz_min, WithinAbs(-0.1, 1e-9));
        CHECK(l.rule == Rule::Depth);
    }
    SECTION("the commanded Z stays at 0.08 mm") {
        const FirstLayerTestLimits l = first_layer_test_limits(0.1, 0., 1.);
        CHECK_THAT(l.dz_min, WithinAbs(-0.02, 1e-9));
        CHECK(l.rule == Rule::CommandedZ);
        CHECK_THAT(first_layer_test_limits(0.2, -0.1, 0.8).dz_min, WithinAbs(-0.02, 1e-9));
    }
    SECTION("the lowest square is not over-filled by more than half") {
        CHECK_THAT(first_layer_test_limits(0.2, 0., 1.).dz_min, WithinAbs(-0.0667, 1e-4));
        const FirstLayerTestLimits l = first_layer_test_limits(0.2, 0., 1.1);
        CHECK_THAT(l.dz_min, WithinAbs(-0.0533, 1e-4));
        CHECK(l.rule == Rule::OverFill);
        CHECK_THAT(l.lowest(), WithinAbs(-0.05, 1e-9));
        CHECK_THAT(1.1 * 0.2 / (0.2 + l.dz_min), WithinAbs(1.5, 1e-9));
    }
    SECTION("a printer that is already very low allows only higher squares, or nothing") {
        CHECK_THAT(first_layer_test_limits(0.2, -0.15, 1.).dz_min, WithinAbs(0.03, 1e-9));
        CHECK_FALSE(first_layer_test_limits(0.2, -0.15, 1.).impossible());
        CHECK(first_layer_test_limits(0.2, -0.3, 1.).impossible());
    }
    SECTION("a positive offset does not allow more") {
        CHECK_THAT(first_layer_test_limits(0.2, 0.3, 1.1).dz_min, WithinAbs(first_layer_test_limits(0.2, 0., 1.1).dz_min, 1e-9));
    }
    SECTION("the highest") {
        CHECK_THAT(first_layer_test_limits(0.2, 0., 1.).dz_max, WithinAbs(0.1, 1e-9));
        CHECK_THAT(first_layer_test_limits(0.4, 0., 1.).dz_max, WithinAbs(0.15, 1e-9));
    }
    // Whatever the presets say, no square is commanded under 0.08 mm or more than 0.10 mm under today's height.
    for (int h = 6; h <= 60; h += 2)
        for (int z = -30; z <= 30; z += 5)
            for (int f = 80; f <= 125; f += 5) {
                const FirstLayerTestLimits l = first_layer_test_limits(h / 100., z / 100., f / 100.);
                if (l.impossible())
                    continue;
                CAPTURE(h, z, f);
                REQUIRE((h + z) / 100. + l.lowest() >= 0.08 - 1e-9);
                REQUIRE(l.lowest() >= -0.1 - 1e-9);
                REQUIRE(l.lowest() >= -0.4 * h / 100. - 1e-9);
                REQUIRE(l.allows(l.lowest()));
                REQUIRE(l.allows(l.highest()));
                REQUIRE_FALSE(l.allows(l.lowest() - 0.01));
            }
}

TEST_CASE("First layer test: the travel height clears the highest square", "[FirstLayerTest]")
{
    CHECK_THAT(first_layer_test_safe_z(0.2, 0., 0.04, 0.), WithinAbs(0.84, 1e-9));
    CHECK_THAT(first_layer_test_safe_z(0.2, 0., -0.02, 0.4), WithinAbs(0.8, 1e-9));
    CHECK_THAT(first_layer_test_safe_z(0.2, -0.05, 0.04, 1.5), WithinAbs(1.69, 1e-9));
}

TEST_CASE("First layer test: the values the dialog opens with", "[FirstLayerTest]")
{
    const auto z = [](const FirstLayerTestSetup &s) { return first_layer_test_default_z_offsets(s, first_layer_test_default_flows(s).to); };
    SECTION("0.4 nozzle") {
        CHECK(first_layer_test_values(z(setup())) == std::vector<double>{ -0.04, -0.02, 0., 0.02, 0.04 });
        CHECK(first_layer_test_values(first_layer_test_default_flows(setup())) == std::vector<double>{ 0.9, 0.95, 1., 1.05, 1.1 });
    }
    SECTION("0.2 nozzle: clipped to the limits") {
        CHECK(first_layer_test_values(z(setup(0.1, 0.2))) == std::vector<double>{ -0.02, 0., 0.02, 0.04 });
    }
    SECTION("every setup opens with a test that can print") {
        for (double h : { 0.08, 0.1, 0.12, 0.16, 0.2, 0.25, 0.3, 0.42, 0.5 })
            for (double offset : { -0.08, -0.05, -0.02, 0., 0.03 })
                for (double flow : { 0.5, 0.8, 0.93, 1., 1.02, 1.2, 1.25, 1.6 }) {
                    FirstLayerTestSetup s = setup(h);
                    s.z_offset            = offset;
                    s.flow                = flow;
                    const FirstLayerTestRange flows = first_layer_test_default_flows(s);
                    CAPTURE(h, offset, flow, flows.from, flows.to);
                    CHECK(flows.from >= 0.8 - 1e-9);
                    CHECK(flows.to <= 1.25 + 1e-9);
                    if (first_layer_test_limits(h, offset, flows.to).impossible())
                        continue;
                    CHECK(plan(s, first_layer_test_default_z_offsets(s, flows.to), flows).valid());
                }
    }
}

TEST_CASE("First layer test: the plan", "[FirstLayerTest]")
{
    const FirstLayerTest test = plan(setup(), { -0.04, 0.04, 0.02 });
    REQUIRE(test.valid());
    CHECK(test.z_offsets == std::vector<double>{ 0.04, 0.02, 0., -0.02, -0.04 }); // highest first
    CHECK(test.flows.front() == 0.9);
    CHECK(test.flows.back() == 1.1);

    CHECK_FALSE(plan(setup(), { -0.06, 0.04, 0.02 }).valid());                       // past the limit at flow 1.10
    CHECK(plan(setup(), { -0.06, 0.04, 0.02 }, { 0.9, 1., 0.05 }).valid());         // but not at 1.00
    CHECK_FALSE(plan(setup(), { 0., 0.12, 0.02 }).valid());                          // too high
    CHECK_FALSE(plan(setup(), { -0.04, 0.04, 0.01 }).valid());                       // 9 rows
    CHECK_FALSE(plan(setup(), { 0., 0., 0. }, { 0.7, 1., 0.1 }).valid());
    CHECK_FALSE(plan(setup(), { 0., 0., 0. }, { 1., 1.3, 0.1 }).valid());
    CHECK_FALSE(plan(setup(), { 0.02, -0.02, 0.02 }).valid());
    CHECK_FALSE(plan(setup(), { -0.02, 0.02, 0. }).valid());
    CHECK_FALSE(plan(setup(0.), { 0., 0., 0. }).valid());
    CHECK(plan(setup(), { 0., 0., 0. }).rows() == 1); // the flow alone
    // The filament's offset counts like the printer's.
    FirstLayerTestSetup low = setup();
    low.z_offset            = -0.05;
    low.filament_z_offset   = -0.05;
    CHECK_FALSE(plan(low, { -0.04, 0., 0.02 }).valid());
    CHECK(plan(low, { -0.02, 0., 0.02 }).valid());

    const Calib_Params params = first_layer_test_calib_params(test);
    CHECK(params.mode == CalibMode::Calib_First_Layer);
    CHECK(params.first_layer_test_z_offsets == test.z_offsets);
    CHECK(params.first_layer_test_height == 0.2);
}

TEST_CASE("First layer test: the grid on the bed", "[FirstLayerTest]")
{
    const FirstLayerTest five  = plan(setup(), { -0.04, 0.04, 0.02 });
    const FirstLayerTest seven = plan(setup(), { -0.03, 0.03, 0.01 }, { 0.8, 1.1, 0.05 });
    REQUIRE(seven.rows() == 7);
    REQUIRE(seven.columns() == 7);

    const FirstLayerTestLayout x1 = first_layer_test_layout(five, bed(256., 256.));
    CHECK_THAT(x1.square, WithinAbs(18., 1e-9));
    CHECK_THAT(x1.size.x(), WithinAbs(114., 1e-9));
    CHECK_THAT(x1.size.y(), WithinAbs(114., 1e-9));
    CHECK_THAT(x1.origin.x(), WithinAbs(71., 1e-5));

    const FirstLayerTestLayout mini = first_layer_test_layout(seven, bed(180., 180.));
    CHECK_THAT(mini.square, WithinAbs(18., 1e-9));
    CHECK_THAT(mini.size.x(), WithinAbs(156., 1e-9));

    const FirstLayerTestLayout small = first_layer_test_layout(seven, bed(130., 130.));
    CHECK(small.fits());
    CHECK(small.square < 18.);
    CHECK(small.square >= 12.);
    CHECK_FALSE(first_layer_test_layout(seven, bed(120., 120.)).fits());
    CHECK_FALSE(first_layer_test_layout(five, {}).fits());

    // A round bed: the corners count.
    Pointfs round;
    for (int i = 0; i < 64; ++i)
        round.emplace_back(80. * std::cos(i * M_PI / 32.), 80. * std::sin(i * M_PI / 32.));
    const FirstLayerTestLayout delta = first_layer_test_layout(five, round);
    REQUIRE(delta.fits());
    CHECK((0.5 * delta.size).norm() <= 80.);
    CHECK_THAT(delta.origin.x() + 0.5 * delta.size.x(), WithinAbs(0., 1e-5));

    CHECK_THAT(first_layer_test_layout(plan(setup(0.4, 0.8), { -0.04, 0.04, 0.02 }), bed(256., 256.)).square, WithinAbs(32., 1e-9));
}

TEST_CASE("First layer test: the estimate is near the sliced print", "[FirstLayerTest]")
{
    // Sliced for an X1 Carbon with PLA, without its start G-code: 12.0 min and 3.0 g, 23.7 min with a 0.2 mm nozzle.
    const FirstLayerTest         five = plan(setup(), { -0.04, 0.04, 0.02 });
    const FirstLayerTestEstimate x1   = first_layer_test_estimate(five, first_layer_test_layout(five, bed(256., 256.)), 0.5, 105., 500., 1.26);
    CHECK_THAT(x1.minutes, WithinAbs(12., 1.2));
    CHECK_THAT(x1.grams, WithinAbs(3.1, 0.3));
    const FirstLayerTest         fine    = plan(setup(0.1, 0.2), { -0.02, 0.04, 0.02 });
    const FirstLayerTestEstimate fine_x1 = first_layer_test_estimate(fine, first_layer_test_layout(fine, bed(256., 256.)), 0.25, 70., 500., 1.26);
    CHECK_THAT(fine_x1.minutes, WithinAbs(23.7, 2.4));
    CHECK(first_layer_test_estimate(five, {}, 0.5, 105., 500., 1.26).minutes == 0.);
}

TEST_CASE("First layer test: what it takes from the presets", "[FirstLayerTest]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "initial_layer_print_height", "0.25" }, { "bottom_solid_infill_flow_ratio", "0.97" }, { "z_offset", "-0.02" },
                                    { "nozzle_diameter", "0.6" }, { "printable_area", "0x0,350x0,350x320,0x320" } });
    config.option<ConfigOptionFloats>("filament_z_offset", true)->values = { 0.03 };
    const FirstLayerTestSetup s = first_layer_test_setup(config, config, config);
    CHECK_THAT(s.layer_height, WithinAbs(0.25, 1e-9));
    CHECK_THAT(s.nozzle_diameter, WithinAbs(0.6, 1e-9));
    CHECK_THAT(s.flow, WithinAbs(0.97, 1e-9));
    CHECK_THAT(s.z_sum(), WithinAbs(0.01, 1e-9));

    CHECK(get_extents(first_layer_test_printable(config)).size().x() == 350.);
    // Two nozzles: what both reach.
    config.option<ConfigOptionPointsGroups>("extruder_printable_area", true)->values = { bed(325., 320.), { { 25., 0. }, { 350., 0. }, { 350., 320. }, { 25., 320. } } };
    const BoundingBoxf both = get_extents(first_layer_test_printable(config));
    CHECK_THAT(both.min.x(), WithinAbs(25., 1e-5));
    CHECK_THAT(both.max.x(), WithinAbs(325., 1e-5));

    CHECK(start_gcode_moves_z("G28\nG29.1 Z{-0.04} ; for Textured PEI Plate\n"));
    CHECK(start_gcode_moves_z("  SET_GCODE_OFFSET Z=0.05 MOVE=1"));
    CHECK(start_gcode_moves_z("SET_GCODE_OFFSET X=0 Z_ADJUST=-.1"));
    CHECK_FALSE(start_gcode_moves_z("G29.1 Z{+0.0} ; clear z-trim value first\nG1 Z5\n; G29.1 Z{-0.04}\nSET_GCODE_OFFSET Z=0"));
    CHECK_FALSE(start_gcode_moves_z(""));
}

TEST_CASE("First layer test: labels, names and notches", "[FirstLayerTest]")
{
    CHECK(first_layer_test_z_label(-0.04) == "-4");
    CHECK(first_layer_test_z_label(0.) == "0");
    CHECK(first_layer_test_z_label(0.02) == "+2");
    CHECK(first_layer_test_z_label(0.1) == "+10");
    CHECK(first_layer_test_flow_label(0.95) == "95");
    CHECK(first_layer_test_flow_label(1.1) == "110");

    CHECK(first_layer_test_square_name(2, 5) == "FL_r02_c05");
    CHECK(first_layer_test_square_from_name("FL_r02_c05") == std::pair<int, int>(2, 5));
    for (const char *other : { "FL_flow", "FL_z_offset", "FL_r02_c05_copy", "FL_r02", "cube", "", "SG_col_01" })
        CHECK(first_layer_test_square_from_name(other) == std::pair<int, int>(-1, -1));

    for (double nozzle : { 0.2, 0.4, 0.6, 0.8 }) {
        const FirstLayerTest       test   = plan(setup(0.3, nozzle), { -0.03, 0.03, 0.01 }, { 0.8, 1.1, 0.05 });
        const FirstLayerTestLayout layout = first_layer_test_layout(test, bed(350., 350.));
        REQUIRE(layout.fits());
        for (int row : { 0, 3, 6 })
            for (int column : { 0, 6 }) {
                CAPTURE(nozzle, row, column);
                const ExPolygon outline = first_layer_test_square_outline(test, layout, row, column);
                CHECK(outline.contour.is_counter_clockwise());
                CHECK(outline.is_valid());
                CHECK(notch_count(outline) == row + 1 + column + 1);
                TriangleMesh mesh = make_first_layer_test_square(test, layout, row, column);
                CHECK(its_num_open_edges(mesh.its) == 0);
                CHECK_THAT(mesh.volume(), WithinAbs(outline.area() * SCALING_FACTOR * SCALING_FACTOR * 0.3, 0.05));
                CHECK_THAT(mesh.bounding_box().size().x(), WithinAbs(layout.square, 1e-3));
            }
    }
}

TEST_CASE("First layer test: the objects on the plate", "[FirstLayerTest]")
{
    FirstLayerTest test = plan_first_layer_test(setup(), { -0.04, 0.04, 0.02 }, { 0.9, 1.1, 0.1 }, ipArchimedeanChords, 2);
    REQUIRE(test.valid());
    const FirstLayerTestLayout layout = first_layer_test_layout(test, bed(256., 256.));
    Model                      model;
    make_first_layer_test(model, test, layout);
    REQUIRE(model.objects.size() == 2 + 5 * 3);
    CHECK(model.objects[0]->name == first_layer_test_flow_strip_name);
    CHECK(model.objects[1]->name == first_layer_test_z_strip_name);
    CHECK(model.objects[2]->name == "FL_r00_c00");
    CHECK(model.objects[3]->name == "FL_r00_c01");
    CHECK(model.objects.back()->name == "FL_r04_c02");

    BoundingBoxf3 all;
    for (const ModelObject *object : model.objects) {
        CAPTURE(object->name);
        const BoundingBoxf3 box = object->instance_bounding_box(0);
        all.merge(box);
        CHECK_THAT(box.min.z(), WithinAbs(0., 1e-6));
        CHECK(object->config.option("extruder")->getInt() == 2);
        CHECK(object->config.opt_int("wall_filament") == 2);
        if (first_layer_test_square_from_name(object->name).first >= 0) {
            CHECK_THAT(box.max.z(), WithinAbs(0.2, 1e-6));
            CHECK(object->config.option("bottom_surface_pattern")->getInt() == int(ipArchimedeanChords));
        } else
            CHECK_THAT(box.max.z(), WithinAbs(1., 1e-6));
        // Nothing closer than the gap.
        for (const ModelObject *other : model.objects)
            if (other != object) {
                BoundingBoxf3 grown = other->instance_bounding_box(0);
                grown.offset(2.9);
                CHECK_FALSE(grown.overlap(box));
            }
    }
    CHECK_THAT(all.min.x(), WithinAbs(layout.origin.x(), 1e-3));
    CHECK_THAT(all.min.y(), WithinAbs(layout.origin.y(), 1e-3));
    CHECK_THAT(all.size().x(), WithinAbs(layout.size.x(), 1e-3));
    CHECK_THAT(all.size().y(), WithinAbs(layout.size.y(), 1e-3));
    CHECK_THAT(model.objects[4]->config.opt_float("bottom_solid_infill_flow_ratio"), WithinAbs(1.1, 1e-9));
    // The highest row is at the back.
    CHECK(model.objects[2]->instance_bounding_box(0).min.y() > model.objects.back()->instance_bounding_box(0).max.y());

    Model none;
    make_first_layer_test(none, test, FirstLayerTestLayout());
    CHECK(none.objects.empty());
}

TEST_CASE("First layer test: the list of tests and the value to save", "[FirstLayerTest]")
{
    const fs::path root = edge_test::snorca_tests_dir() / fs::unique_path("first_layer_%%%%%%%%");
    fs::create_directories(root);
    const std::string file = (root / "first_layer_tests.json").string();

    FirstLayerTestRecord record;
    record.time                    = 1798560000;
    record.printer_preset          = "Printer 0.4";
    record.process_preset          = "0.20mm Standard";
    record.filament_preset         = "PLA \xc3\xa9";
    record.setup                   = setup();
    record.setup.z_offset          = 0.01;
    record.setup.filament_z_offset = -0.03;
    record.setup.flow              = 0.97;
    record.z_offsets               = { 0.02, 0., -0.02 };
    record.flows                   = { 0.9, 1. };
    record.pattern                 = "monotonic";
    record.plate                   = "Textured PEI Plate";
    REQUIRE(add_first_layer_test_record(file, record));

    std::vector<FirstLayerTestRecord> read = load_first_layer_test_records(file);
    REQUIRE(read.size() == 1);
    CHECK(read[0].time == record.time);
    CHECK(read[0].printer_preset == record.printer_preset);
    CHECK(read[0].process_preset == record.process_preset);
    CHECK(read[0].filament_preset == record.filament_preset);
    CHECK(read[0].z_offsets == record.z_offsets);
    CHECK(read[0].flows == record.flows);
    CHECK(read[0].pattern == record.pattern);
    CHECK(read[0].plate == record.plate);
    CHECK_THAT(read[0].setup.z_offset, WithinAbs(0.01, 1e-12));
    CHECK_THAT(read[0].setup.filament_z_offset, WithinAbs(-0.03, 1e-12));
    CHECK_THAT(read[0].setup.flow, WithinAbs(0.97, 1e-12));
    CHECK_THAT(read[0].setup.layer_height, WithinAbs(0.2, 1e-12));

    for (int i = 1; i <= 25; ++i) {
        record.time = 1798560000 + i;
        REQUIRE(add_first_layer_test_record(file, record));
    }
    read = load_first_layer_test_records(file);
    REQUIRE(read.size() == FIRST_LAYER_TEST_RECORDS);
    CHECK(read.front().time == 1798560025); // newest first

    CHECK(parse_first_layer_test_records("not json").empty());
    CHECK(parse_first_layer_test_records(R"({"tests":[{"time":1}]})").empty());
    CHECK(load_first_layer_test_records((root / "none.json").string()).empty());

    // From the values the test was made with.
    CHECK_THAT(first_layer_test_saved_z(-0.03, -0.02), WithinAbs(-0.05, 1e-12));
    CHECK_THAT(first_layer_test_saved_z(0.02, -0.02), WithinAbs(0., 1e-12));
    CHECK_THAT(first_layer_test_saved_z(0.015, 0.04), WithinAbs(0.055, 1e-12));

    boost::system::error_code ec;
    fs::remove(file, ec);
    fs::remove(root, ec);
}
