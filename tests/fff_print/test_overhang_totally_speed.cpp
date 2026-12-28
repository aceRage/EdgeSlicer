// Ported from OrcaSlicer #18556 (a20ecef656): overhang_totally_speed, the speed of a fully overhanging wall that is not a
// straight line.
#include <catch2/catch.hpp>

#include <cmath>
#include <set>
#include <string>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include "test_data.hpp"

using namespace Slic3r;

namespace {

// The bridge speed is 25 and the 75-87% overhang speed 12.
DynamicPrintConfig overhang_totally_speed_config(const std::string &totally_speed, bool overhang_speed)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "detect_overhang_wall", "1" },
        { "enable_overhang_speed", overhang_speed ? "1" : "0" },
        { "slowdown_for_curled_perimeters", "0" },
        { "overhang_4_4_speed", "12" },
        { "overhang_totally_speed", totally_speed },
        { "bridge_speed", "25" },
        { "outer_wall_speed", "60" },
        { "inner_wall_speed", "60" },
        { "filament_max_volumetric_speed", "100" },
        { "slow_down_for_layer_cooling", "0" },
        { "wipe", "0" },
        { "machine_start_gcode", "" },
        { "machine_end_gcode", "" },
    });
    return config;
}

// A 10 x 10 mm plate on a 2 x 2 mm pillar: the walls of the plate's first layer are square loops in mid air,
// overhang walls that are not straight lines.
TriangleMesh plate_on_small_pillar()
{
    TriangleMesh mesh  = make_cube(2., 2., 1.);
    TriangleMesh plate = make_cube(10., 10., 0.6);
    plate.translate(-4.f, -4.f, 1.f);
    mesh.merge(plate);
    return mesh;
}

// A 20 x 20 mm plate on an L-shaped base, with one 10 x 10 mm corner in mid air at x and y from 10 to 20.
TriangleMesh plate_with_corner_in_air()
{
    TriangleMesh mesh  = make_cube(20., 10., 1.);
    TriangleMesh side  = make_cube(10., 10., 1.);
    TriangleMesh plate = make_cube(20., 20., 0.6);
    side.translate(0.f, 10.f, 0.f);
    plate.translate(0.f, 0.f, 1.f);
    mesh.merge(side);
    mesh.merge(plate);
    return mesh;
}

// The speeds of the overhang walls in the G-code, rounded to mm/s.
std::set<int> overhang_wall_speeds(const std::string &output, const DynamicPrintConfig &config)
{
    const std::string &role_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    ExtrusionRole      role     = erNone;
    std::set<int>      speeds;
    GCodeReader        parser;
    parser.apply_config(config);
    parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string comment(line.comment());
        if (comment.rfind(role_tag, 0) == 0)
            role = ExtrusionEntity::string_to_role(comment.substr(role_tag.size()));
        if (role == erOverhangPerimeter && line.extruding(self) && line.dist_XY(self) > EPSILON)
            speeds.insert(int(std::lround(line.new_F(self) / 60.)));
    });
    return speeds;
}

std::set<int> overhang_wall_speeds(const TriangleMesh &mesh, const DynamicPrintConfig &config)
{
    return overhang_wall_speeds(Test::slice({ mesh }, config), config);
}

} // namespace

TEST_CASE("A fully overhanging wall that is not straight prints at overhang_totally_speed", "[GCode][orca18556]")
{
    const std::string totally_speed  = GENERATE(as<std::string>{}, "0", "7", "10%");
    const bool        overhang_speed = GENERATE(false, true);
    CAPTURE(totally_speed, overhang_speed);
    const std::set<int> speeds = overhang_wall_speeds(plate_on_small_pillar(), overhang_totally_speed_config(totally_speed, overhang_speed));

    // 0, or overhang speeds off, keeps the bridge speed. 10% is of the 60 mm/s wall speed.
    const int expected = ! overhang_speed || totally_speed == "0" ? 25 : totally_speed == "7" ? 7 : 6;
    CHECK(speeds == std::set<int>{ expected });
}

TEST_CASE("A fully overhanging corner prints at overhang_totally_speed wherever its loop starts", "[GCode][orca18556]")
{
    // The seam or the start of an Arachne loop can cut the corner's L-shaped overhang into two straight halves.
    const std::string generator = GENERATE(as<std::string>{}, "classic", "arachne");
    const std::string seam      = GENERATE(as<std::string>{}, "aligned", "back");
    const int         angle     = GENERATE(0, 45, 90, 180, 270);
    CAPTURE(generator, seam, angle);
    DynamicPrintConfig config = overhang_totally_speed_config("7", true);
    config.set_deserialize_strict({ { "wall_generator", generator }, { "seam_position", seam } });
    TriangleMesh mesh = plate_with_corner_in_air();
    mesh.rotate_z(float(angle * M_PI / 180.));
    CHECK(overhang_wall_speeds(mesh, config) == std::set<int>{ 7 });
}

TEST_CASE("A fully overhanging corner prints at overhang_totally_speed with a seam painted on it", "[GCode][orca18556]")
{
    // The seam placer keeps an automatic seam off overhangs, but a painted one cuts the corner's overhang in two.
    const std::string generator = GENERATE(as<std::string>{}, "classic", "arachne");
    CAPTURE(generator);
    DynamicPrintConfig config = overhang_totally_speed_config("7", true);
    config.set_deserialize_strict({ { "wall_generator", generator } });
    const TriangleMesh mesh = plate_with_corner_in_air();
    Print print;
    Model model;
    Test::init_print({ mesh }, print, model, config);
    // Paint the plate's two sides that meet at the corner.
    ModelVolume     &volume = *model.objects.front()->volumes.front();
    TriangleSelector selector(volume.mesh());
    size_t           painted = 0;
    // init_print may move the mesh, so the corner is found from the volume's own box.
    const BoundingBoxf3 box = volume.mesh().bounding_box();
    const auto         &its = volume.mesh().its;
    for (size_t idx = 0; idx < its.indices.size(); ++idx) {
        bool x_side = true, y_side = true, plate = true;
        for (int corner = 0; corner < 3; ++corner) {
            const Vec3f &vertex = its.vertices[its.indices[idx][corner]];
            x_side = x_side && std::abs(vertex.x() - box.max.x()) < 1e-3;
            y_side = y_side && std::abs(vertex.y() - box.max.y()) < 1e-3;
            plate  = plate && vertex.z() - box.min.z() > 1. - 1e-3;
        }
        if (plate && (x_side || y_side)) {
            selector.set_facet(int(idx), EnforcerBlockerType::ENFORCER);
            ++painted;
        }
    }
    REQUIRE(painted == 4);
    REQUIRE(volume.seam_facets.set(selector));
    DynamicPrintConfig full_config = DynamicPrintConfig::full_print_config();
    full_config.apply(config);
    full_config.set_key_value("gcode_comments", new ConfigOptionBool(true));
    print.apply(model, full_config);
    CHECK(overhang_wall_speeds(Test::gcode(print), config) == std::set<int>{ 7 });
}

TEST_CASE("overhang_totally_speed uses the reference wall speed of the other overhang speeds", "[GCode][orca18556]")
{
    SECTION("With Slow down for curled perimeters, it is limited to the 75-87% speed") {
        const std::string totally_speed = GENERATE(as<std::string>{}, "7", "20");
        CAPTURE(totally_speed);
        DynamicPrintConfig config = overhang_totally_speed_config(totally_speed, true);
        config.set_deserialize_strict({ { "slowdown_for_curled_perimeters", "1" } });
        CHECK(overhang_wall_speeds(plate_on_small_pillar(), config) == std::set<int>{ totally_speed == "7" ? 7 : 12 });
    }
    SECTION("It is never faster than the wall speed") {
        CHECK(overhang_wall_speeds(plate_on_small_pillar(), overhang_totally_speed_config("100", true)) == std::set<int>{ 60 });
    }
    SECTION("A percentage is of the wall speed after the volumetric limit") {
        // The filament limits the 60 mm/s walls to far less, so 50% is half the speed at 100%.
        auto speed_at = [](const std::string &totally_speed) {
            DynamicPrintConfig config = overhang_totally_speed_config(totally_speed, true);
            config.set_deserialize_strict({ { "filament_max_volumetric_speed", "2" } });
            const std::set<int> speeds = overhang_wall_speeds(plate_on_small_pillar(), config);
            REQUIRE(speeds.size() == 1);
            return *speeds.begin();
        };
        const int full = speed_at("100%");
        CAPTURE(full);
        REQUIRE(full < 30);
        CHECK(std::abs(speed_at("50%") - full / 2.) <= 1.);
    }
}
