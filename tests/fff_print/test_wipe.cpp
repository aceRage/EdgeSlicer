#include <catch2/catch.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/calib.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

DynamicPrintConfig wipe_config(const char *wall_generator, bool wipe_inward,
                               const char *wipe_inward_distance = "50%",
                               const char *seam_gap = "10%", bool wipe_on_loops = false,
                               const char *wall_loops = "2",
                               const char *wall_sequence = "inner wall/outer wall",
                               bool alternate_extra_wall = false,
                               const char *sparse_infill_density = "0%",
                               const char *seam_position = "aligned")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "nozzle_diameter",             "0.4" },
        { "layer_height",                "0.2" },
        { "initial_layer_print_height",  "0.2" },
        { "line_width",                  "0.45" },
        { "outer_wall_line_width",       "0" }, // Orca: Auto must use the actual path width.
        { "wall_loops",                  wall_loops },
        { "wall_generator",              wall_generator },
        { "wall_sequence",               wall_sequence },
        { "top_shell_layers",            "0" },
        { "bottom_shell_layers",         "0" },
        { "sparse_infill_density",       sparse_infill_density },
        { "seam_position",               seam_position },
        { "seam_gap",                    seam_gap },
        { "wipe",                        "1" },
        { "wipe_distance",               "2" },
        { "retraction_length",           "0.8" },
        { "retract_when_changing_layer", "1" },
        { "wipe_inward",                 wipe_inward ? "1" : "0" },
        { "wipe_inward_distance",        wipe_inward_distance },
        { "wipe_on_loops",               wipe_on_loops ? "1" : "0" },
        { "alternate_extra_wall",        alternate_extra_wall ? "1" : "0" },
        { "gcode_comments",              "1" },
        { "machine_start_gcode",         "" },
        { "machine_end_gcode",           "" },
    });
    return config;
}

struct WipeTrajectory {
    Vec2d start;
    double z;
    std::vector<Vec2d> destinations;
};

std::vector<WipeTrajectory> wipe_trajectories(const std::string &gcode)
{
    const std::string &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    const std::string &end_tag   = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End);
    std::vector<WipeTrajectory> trajectories;
    bool in_wipe = false;

    GCodeReader parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view comment = line.comment();
        if (comment.find(start_tag) != std::string_view::npos) {
            in_wipe = true;
            trajectories.push_back({Vec2d(self.x(), self.y()), self.z(), {}});
            return;
        }
        if (comment.find(end_tag) != std::string_view::npos) {
            in_wipe = false;
            return;
        }
        if (in_wipe && line.dist_XY(self) > EPSILON)
            trajectories.back().destinations.emplace_back(line.new_X(self), line.new_Y(self));
    });
    return trajectories;
}

std::vector<Vec2d> wipe_destinations(const std::string &gcode)
{
    std::vector<Vec2d> destinations;
    for (const WipeTrajectory &trajectory : wipe_trajectories(gcode))
        destinations.insert(destinations.end(), trajectory.destinations.begin(), trajectory.destinations.end());
    return destinations;
}

bool trajectories_differ(const std::vector<Vec2d> &lhs, const std::vector<Vec2d> &rhs)
{
    if (lhs.size() != rhs.size())
        return true;
    for (size_t i = 0; i < lhs.size(); ++i)
        if ((lhs[i] - rhs[i]).norm() > 0.01)
            return true;
    return false;
}

double trajectory_length(const WipeTrajectory &trajectory)
{
    double length = 0.;
    Vec2d previous = trajectory.start;
    for (const Vec2d &destination : trajectory.destinations) {
        length += (destination - previous).norm();
        previous = destination;
    }
    return length;
}

} // namespace

TEST_CASE("Wipe retraction preserves fractional speed with inward wipe disabled", "[Wipe][Regression]")
{
    const char *retraction_speed = GENERATE("25.25", "25.5", "25.75");
    const char *relative_e = GENERATE("0", "1");
    INFO("retraction speed: " << retraction_speed);
    INFO("relative E: " << relative_e);
    DynamicPrintConfig config = wipe_config("classic", false);
    config.set_deserialize_strict({
        {"gcode_flavor", "marlin2"},
        {"use_relative_e_distances", relative_e},
        {"retraction_speed", retraction_speed},
        {"retraction_length", "0.8"},
        {"retract_before_wipe", "0%"},
        {"retract_after_wipe", "0%"},
        {"role_based_wipe_speed", "0"},
        {"wipe_speed", "100"},
        {"wipe_distance", "2"},
    });
    const std::string output = slice({make_cube(10., 10., 1.)}, config);
    const auto &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    const auto &end_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End);
    double before_wipe = 0.;
    double during_wipe = 0.;
    bool in_wipe = false;
    bool complete = false;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (complete)
            return;
        if (line.comment().find(start_tag) != std::string_view::npos) {
            in_wipe = true;
        } else if (in_wipe && line.comment().find(end_tag) != std::string_view::npos) {
            complete = true;
        } else if (line.retracting(self)) {
            (in_wipe ? during_wipe : before_wipe) -= line.dist_E(self);
        } else if (line.extruding(self)) {
            before_wipe = 0.;
        }
    });

    REQUIRE(complete);
    // At 100 mm/s, the 2 mm wipe lasts 0.02 seconds. The remaining part of
    // the configured 0.8 mm retraction must be emitted before that wipe.
    const double expected_during = std::stod(retraction_speed) * 2. / 100.;
    CHECK_THAT(during_wipe, Catch::Matchers::WithinAbs(expected_during, 0.00005));
    CHECK_THAT(before_wipe, Catch::Matchers::WithinAbs(0.8 - expected_during, 0.00005));
}

namespace {

struct WipeFilament
{
    size_t wipes = 0;
    double e_during_wipes = 0.;
};

WipeFilament wipe_filament(const std::string &gcode, const DynamicPrintConfig &config)
{
    const auto &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    const auto &end_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End);
    WipeFilament out;
    bool in_wipe = false;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.comment().find(start_tag) != std::string_view::npos) {
            in_wipe = true;
            ++out.wipes;
        } else if (line.comment().find(end_tag) != std::string_view::npos) {
            in_wipe = false;
        } else if (in_wipe && line.has_e()) {
            out.e_during_wipes += std::abs(line.dist_E(self));
        }
    });
    return out;
}

} // namespace

TEST_CASE("Wipe moves no filament under firmware retraction", "[Wipe][RetractionSplit][Regression]")
{
    // G11 restores only what G10 retracted, so filament moved during a wipe is never restored.
    const char *retract_before_wipe = GENERATE("0%", "70%", "100%");
    const char *relative_e = GENERATE("0", "1");
    CAPTURE(retract_before_wipe, relative_e);
    DynamicPrintConfig config = wipe_config("classic", false);
    config.set_deserialize_strict({
        {"gcode_flavor", "klipper"},
        {"use_firmware_retraction", "1"},
        {"use_relative_e_distances", relative_e},
        {"retract_before_wipe", retract_before_wipe},
        {"retract_after_wipe", "0%"},
    });
    const WipeFilament wipes = wipe_filament(slice({make_cube(10., 10., 1.)}, config), config);
    CHECK(wipes.wipes > 0);
    CHECK_THAT(wipes.e_during_wipes, Catch::Matchers::WithinAbs(0., EPSILON));
}

TEST_CASE("Firmware retraction changes wipe G-code only when wipe is also on", "[Wipe][RetractionSplit][Regression]")
{
    const char *firmware = GENERATE("0", "1");
    const char *wipe = GENERATE("0", "1");
    CAPTURE(firmware, wipe);
    DynamicPrintConfig config = wipe_config("classic", false);
    config.set_deserialize_strict({
        {"gcode_flavor", "klipper"},
        {"use_firmware_retraction", firmware},
        {"wipe", wipe},
        {"retract_before_wipe", "70%"},
        {"retract_after_wipe", "0%"},
        {"retraction_speed", "25.5"},
        {"role_based_wipe_speed", "0"},
        {"wipe_speed", "100"},
        {"wipe_distance", "2"},
    });
    const WipeFilament wipes = wipe_filament(slice({make_cube(10., 10., 1.)}, config), config);
    const bool firmware_on = std::string(firmware) == "1";
    const bool wipe_on = std::string(wipe) == "1";
    if (!wipe_on) {
        CHECK(wipes.wipes == 0);
        CHECK_THAT(wipes.e_during_wipes, Catch::Matchers::WithinAbs(0., EPSILON));
    } else if (firmware_on) {
        CHECK(wipes.wipes > 0);
        CHECK_THAT(wipes.e_during_wipes, Catch::Matchers::WithinAbs(0., EPSILON));
    } else {
        CHECK(wipes.wipes > 0);
        CHECK(wipes.e_during_wipes > EPSILON);
    }
}

TEST_CASE("Inward wipe preserves retraction splits and minimum travel", "[Wipe][RetractionSplit][Regression][slow]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const char *relative_e = GENERATE("0", "1");
    const char *reduce_crossing_wall = GENERATE("0", "1");
    const char *minimum_travel = GENERATE("5", "1", "0");
    const bool wipe_on_loops = GENERATE(false, true);
    const auto split = GENERATE(table<const char *, const char *>({
        {"0%", "50%"}, {"25%", "25%"}, {"100%", "0%"}, {"0%", "100%"}, {"0%", "0%"}
    }));
    const char *before_percent = std::get<0>(split);
    const char *after_percent = std::get<1>(split);
    CAPTURE(wall_generator, relative_e, reduce_crossing_wall, minimum_travel, wipe_on_loops,
            before_percent, after_percent);
    DynamicPrintConfig config = wipe_config(
        wall_generator, true, "50%", "10%", wipe_on_loops, "3", "inner-outer-inner wall");
    config.set_deserialize_strict({
        {"gcode_flavor", "marlin2"},
        {"use_relative_e_distances", relative_e},
        {"reduce_crossing_wall", reduce_crossing_wall},
        {"retraction_minimum_travel", minimum_travel},
        // This case checks the threshold itself, which retract_after_outer_wall overrides after an outer wall.
        {"retract_after_outer_wall", "0"},
        {"retract_when_changing_layer", "0"},
        {"use_firmware_retraction", "0"},
        {"retract_before_wipe", before_percent},
        {"retract_after_wipe", after_percent},
        {"retraction_speed", "25.5"},
        {"role_based_wipe_speed", "0"},
        {"wipe_speed", "100"},
        {"z_hop", "0.4"},
        {"retract_lift_above", "0"},
        {"retract_lift_below", "0"},
    });
    config.set_key_value("z_hop_types", new ConfigOptionEnumsGeneric{zhtNormal});
    config.set_key_value("retract_lift_enforce", new ConfigOptionEnumsGeneric{rletAllSurfaces});
    std::vector<bool> regular_wipes;
    for (bool inward : {false, true}) {
        config.set_key_value("wipe_inward", new ConfigOptionBool(inward));
        const std::string output = slice({make_cube(10., 10., 1.)}, config);
        const auto &role_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
        const auto &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
        const auto &end_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End);
        ExtrusionRole role = erNone;
        bool after_outer_wall = false;
        bool in_wipe = false;
        bool wipe_seen = false;
        size_t transitions = 0;
        size_t same_layer_transitions = 0;
        size_t outer_wipes = 0;
        double before_wipe = 0.;
        double during_wipe = 0.;
        double after_wipe = 0.;
        double wipe_length = 0.;
        double lift = 0.;
        double outer_z = 0.;
        GCodeReader parser;
        parser.apply_config(config);
        parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
            if (line.comment().find(role_tag) == 0)
                role = ExtrusionEntity::string_to_role(line.comment().substr(role_tag.size()));
            if (line.comment().find(start_tag) == 0) {
                in_wipe = true;
                wipe_seen = true;
                if (after_outer_wall)
                    ++outer_wipes;
            } else if (line.comment().find(end_tag) == 0) {
                in_wipe = false;
            }
            if (line.extruding(self) && line.dist_XY(self) > EPSILON) {
                if (role == erExternalPerimeter) {
                    after_outer_wall = true;
                    before_wipe = during_wipe = after_wipe = wipe_length = lift = 0.;
                    wipe_seen = false;
                    outer_z = line.new_Z(self);
                } else if (after_outer_wall) {
                    REQUIRE(role == erPerimeter);
                    const bool retract = inward ? regular_wipes.at(transitions) : wipe_seen;
                    if (!inward)
                        regular_wipes.push_back(wipe_seen);
                    CHECK(wipe_seen == retract);
                    if (retract)
                        REQUIRE(wipe_length > EPSILON);
                    else
                        CHECK_THAT(wipe_length, Catch::Matchers::WithinAbs(0., EPSILON));
                    ++transitions;
                    const double layer_rise = std::max(0., double(self.z()) - outer_z);
                    if (layer_rise < EPSILON)
                        ++same_layer_transitions;
                    // Inward wiping must use the same retraction decisions as
                    // regular wiping, including a longer first-layer transition.
                    // The 1 mm threshold also catches a wipe endpoint that would
                    // make an otherwise short travel long enough to retract.
                    // Otherwise the configured split is limited by the time available
                    // at 100 mm/s, with any excess retracted before the wipe.
                    const double expected_after = retract ? 0.8 * std::stod(after_percent) / 100. : 0.;
                    const double requested_before = retract ? 0.8 * std::stod(before_percent) / 100. : 0.;
                    const double expected_during = retract ? std::min(0.8 - requested_before - expected_after,
                                                                      25.5 * wipe_length / 100.) : 0.;
                    const double expected_before = retract ? 0.8 - expected_during - expected_after : 0.;
                    CHECK_THAT(before_wipe, Catch::Matchers::WithinAbs(expected_before, 0.0001));
                    CHECK_THAT(during_wipe, Catch::Matchers::WithinAbs(expected_during, 0.0001));
                    CHECK_THAT(after_wipe, Catch::Matchers::WithinAbs(expected_after, 0.0001));
                    CHECK_THAT(lift - layer_rise, Catch::Matchers::WithinAbs(retract ? 0.4 : 0., 0.001));
                    after_outer_wall = false;
                }
            } else if (after_outer_wall) {
                if (line.retracting(self)) {
                    double &portion = in_wipe ? during_wipe : (wipe_seen ? after_wipe : before_wipe);
                    portion -= line.dist_E(self);
                }
                if (in_wipe)
                    wipe_length += line.dist_XY(self);
                lift += std::max(0., double(line.dist_Z(self)));
            }
        });
        // The 1 mm cube has five 0.2 mm layers. Inward wiping follows the
        // ordinary retraction decision at every outer-to-inner wall transition.
        REQUIRE(transitions == 5);
        REQUIRE(same_layer_transitions >= 4);
        REQUIRE(outer_wipes == std::count(regular_wipes.begin(), regular_wipes.end(), true));
        if (std::stod(minimum_travel) == 0.)
            REQUIRE(outer_wipes == transitions);
        else
            REQUIRE(outer_wipes < transitions);
    }
}

TEST_CASE("Changing inward wipe settings preserves the sliced geometry", "[Wipe][Regression]")
{
    const char *key = GENERATE("wipe_inward", "wipe_inward_distance");
    DynamicPrintConfig config = wipe_config("classic", false);
    Print print;
    Model model;
    init_print({make_cube(10., 10., 1.)}, print, model, config);
    gcode(print);
    const PrintObject &object = *print.objects().front();
    REQUIRE(object.is_step_done(posPerimeters));
    REQUIRE(object.is_step_done(posInfill));
    REQUIRE(print.is_step_done(psWipeTower));
    REQUIRE(print.is_step_done(psGCodeExport));

    DynamicPrintConfig changed = config;
    changed.set_deserialize_strict({{key, std::string(key) == "wipe_inward" ? "1" : "75%"}});
    print.apply(model, changed);

    CHECK(print.objects().front()->is_step_done(posPerimeters));
    CHECK(print.objects().front()->is_step_done(posInfill));
    CHECK(print.is_step_done(psWipeTower));
    CHECK_FALSE(print.is_step_done(psGCodeExport));
}

TEST_CASE("Retraction and pressure advance calibration suppress inward wipe overrides", "[Wipe][Regression]")
{
    // Upstream tests Calib_Auto_PA_Line here (upstream value 4), which draws PA lines
    // on top of the printed object. Edge has no Auto_PA_Line: its legacy Calib_PA_Line
    // calibration REPLACES the print with the pure test pattern (writer-direct output
    // in calib.cpp, no object extrusions, no wipe moves), so there is nothing to
    // suppress and REQUIRE_FALSE(empty) cannot hold. Calib_PA_Tower and
    // Calib_Retraction_tower do print the object and cover the suppression path.
    const auto mode = GENERATE(CalibMode::Calib_None, CalibMode::Calib_PA_Tower,
                              CalibMode::Calib_Retraction_tower,
                              CalibMode::Calib_Flow_Rate);
    const char *wall_generator = GENERATE("classic", "arachne");
    const bool per_object = GENERATE(false, true);
    INFO("calibration mode: " << int(mode) << ", wall generator: " << wall_generator
         << ", per-object override: " << per_object);

    const auto trajectories = [&](bool inward) {
        DynamicPrintConfig config = wipe_config(wall_generator, inward && !per_object);
        Print print;
        Model model;
        init_print({make_cube(10., 10., 1.)}, print, model, config);
        if (per_object) {
            model.objects.front()->config.set_key_value("wipe_inward", new ConfigOptionBool(inward));
            print.apply(model, config);
        }
        Calib_Params params;
        params.mode = mode;
        params.start = 0.2;
        params.end = 0.4;
        params.step = 0.1;
        print.set_calib_params(params);
        return wipe_destinations(gcode(print));
    };

    const auto regular = trajectories(false);
    const auto inward = trajectories(true);
    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(inward.empty());
    // Other calibration modes and ordinary prints must still honor the option.
    const bool should_differ = mode == CalibMode::Calib_None || mode == CalibMode::Calib_Flow_Rate;
    CHECK(trajectories_differ(regular, inward) == should_differ);
}

TEST_CASE("Inactive inward wipe settings preserve the exported trajectory", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const bool disable_wiping = GENERATE(false, true);
    DynamicPrintConfig regular = wipe_config(wall_generator, false);
    DynamicPrintConfig inward = wipe_config(wall_generator, true, disable_wiping ? "50%" : "0");
    if (disable_wiping) {
        regular.set_deserialize_strict({{"wipe", "0"}});
        inward.set_deserialize_strict({{"wipe", "0"}});
    }
    const auto regular_paths = wipe_destinations(slice({make_cube(10., 10., 1.)}, regular));
    const auto inward_paths = wipe_destinations(slice({make_cube(10., 10., 1.)}, inward));
    if (!disable_wiping)
        REQUIRE_FALSE(regular_paths.empty());
    CHECK_FALSE(trajectories_differ(regular_paths, inward_paths));
}

TEST_CASE("Inward wipe changes the exported trajectory when outer wall width is Auto", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    const std::vector<Vec2d> regular = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, false)));
    const std::vector<Vec2d> inward = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, true)));

    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(inward.empty());
    REQUIRE(trajectories_differ(regular, inward));
}

TEST_CASE("Inward wipe recognizes an external wall starting on an overhang", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const bool inward = GENERATE(false, true);
    CAPTURE(wall_generator, inward);
    const auto config = wipe_config(wall_generator, inward, "50%", "0%", false,
                                    "3", "inner-outer-inner wall", false, "0%", "back");
    Print print;
    Model model;
    init_print({make_cube(10., 10., 1.)}, print, model, config);
    print.process();
    size_t mixed_loops = 0;
    double external_width = 0.;
    const auto mark_overhangs = [&](auto &&self, ExtrusionEntity *entity) -> void {
        if (auto *collection = dynamic_cast<ExtrusionEntityCollection *>(entity)) {
            for (ExtrusionEntity *child : collection->entities)
                self(self, child);
        } else if (auto *loop = dynamic_cast<ExtrusionLoop *>(entity); loop && is_external_perimeter(loop->role())) {
            // Keep the printed geometry intact and give the back seam overhang
            // roles. The front edge remains an ordinary external-wall segment.
            ExtrusionPaths paths;
            bool has_overhang = false;
            bool has_external = false;
            for (const ExtrusionPath &source : loop->paths) {
                for (size_t i = 1; i < source.polyline.points.size(); ++i) {
                    ExtrusionPath path = source;
                    path.polyline.points = {source.polyline.points[i - 1], source.polyline.points[i]};
                    const bool overhang = path.polyline.points.front().y() > 0 || path.polyline.points.back().y() > 0;
                    path.set_extrusion_role(overhang ? erOverhangPerimeter : erExternalPerimeter);
                    // A wider overhang bead at the seam must not widen the inward offset.
                    if (overhang)
                        path.width *= 2.f;
                    else
                        external_width = std::max(external_width, double(path.width));
                    has_overhang |= overhang;
                    has_external |= !overhang;
                    paths.push_back(std::move(path));
                }
            }
            REQUIRE(has_overhang);
            REQUIRE(has_external);
            loop->paths = std::move(paths);
            ++mixed_loops;
        }
    };
    for (const PrintObject *object : print.objects())
        for (Layer *layer : object->layers())
            for (LayerRegion *region : layer->regions())
                mark_overhangs(mark_overhangs, &region->perimeters);
    REQUIRE(mixed_loops > 0);

    bool has_inward_wipe = false;
    for (const WipeTrajectory &trajectory : wipe_trajectories(gcode(print))) {
        if (trajectory.destinations.empty())
            continue;
        const Vec2d move = trajectory.destinations.front() - trajectory.start;
        if (trajectory.start.x() > 4. && trajectory.start.y() > 4. && move.x() < -0.05 && move.y() < -0.05) {
            has_inward_wipe = true;
            // The 50% offset of the external wall reaches at most its miter at this square corner.
            CHECK(move.norm() < 0.5 * external_width * std::sqrt(2.) + 0.01);
        }
    }
    CHECK(has_inward_wipe == inward);
}

TEST_CASE("Inward wipe keeps its offset when seam gap is zero", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    const std::vector<Vec2d> regular = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, false, "50%", "0%")));
    const std::vector<Vec2d> inward = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, true, "50%", "0%")));

    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(inward.empty());
    REQUIRE(trajectories_differ(regular, inward));
}

TEST_CASE("Inward wipe is retained across layers with a back seam", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    DynamicPrintConfig inward_config = wipe_config(
        wall_generator, true, "50%", "0%", false, "3", "inner-outer-inner wall", false, "0%", "back");
    // Exercise the offset on every layer independently of the travel threshold.
    inward_config.set_deserialize_strict({{"retraction_minimum_travel", "0"}});
    const std::vector<WipeTrajectory> inward = wipe_trajectories(slice({make_cube(27., 27., 1.)}, inward_config));

    REQUIRE_FALSE(inward.empty());
    std::map<double, bool> inward_wipe_by_layer;
    for (const WipeTrajectory &trajectory : inward) {
        bool &has_inward_wipe = inward_wipe_by_layer[trajectory.z];
        if (trajectory.destinations.empty())
            continue;
        const Vec2d first_move = trajectory.destinations.front() - trajectory.start;
        // Orca: a back seam lands on the cube's positive-X/positive-Y corner.
        // Its inward wipe must move diagonally away from both external faces.
        has_inward_wipe = has_inward_wipe ||
            (trajectory.start.x() > 13. && trajectory.start.y() > 13. &&
             first_move.x() < -0.05 && first_move.y() < -0.05);
    }
    REQUIRE(inward_wipe_by_layer.size() == 5);
    for (const auto &[z, has_inward_wipe] : inward_wipe_by_layer) {
        INFO("layer Z: " << z);
        REQUIRE(has_inward_wipe);
    }
}

TEST_CASE("Inward wipe leaves a sandwich wall corner toward the printed material",
          "[Wipe][InwardCornerRegression][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const char *layer_height = GENERATE("0.1", "0.2");
    const char *seam_gap = GENERATE("0%", "10%");
    const bool wipe_on_loops = GENERATE(false, true);
    CAPTURE(wall_generator, layer_height, seam_gap, wipe_on_loops);
    DynamicPrintConfig config = wipe_config(
        wall_generator, true, "50%", seam_gap, wipe_on_loops, "3", "inner-outer-inner wall", false, "0%", "back");
    config.set_deserialize_strict({
        {"layer_height", layer_height},
        {"initial_layer_print_height", layer_height},
        {"initial_layer_line_width", "0.5"},
        {"outer_wall_line_width", "0.42"},
        {"inner_wall_line_width", "0.45"},
        {"elefant_foot_compensation", "0"},
        {"retraction_minimum_travel", "0"},
    });
    size_t outer_wipes = 0;
    const double requested_offset = 0.42 * 0.5;
    for (const WipeTrajectory &trajectory : wipe_trajectories(slice({make_cube(27., 27., 0.6)}, config))) {
        // This back seam lies above x=y=13; the inner walls lie below it.
        if (trajectory.start.x() <= 13. || trajectory.start.y() <= 13.)
            continue;
        ++outer_wipes;
        REQUIRE_FALSE(trajectory.destinations.empty());
        const Vec2d first_move = trajectory.destinations.front() - trajectory.start;
        CHECK(first_move.x() < -0.2 * requested_offset);
        CHECK(first_move.y() < -0.2 * requested_offset);
        CHECK(first_move.norm() > 0.5 * requested_offset);
    }
    REQUIRE(outer_wipes == size_t(std::lround(0.6 / std::stod(layer_height))));
}

TEST_CASE("Literal inward wipe distance is clamped to the outer wall width", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    const std::vector<Vec2d> regular = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, false)));
    const std::vector<Vec2d> full_width = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, true, "100%")));
    const std::vector<Vec2d> oversized = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, wipe_config(wall_generator, true, "2")));

    REQUIRE_FALSE(full_width.empty());
    REQUIRE(trajectories_differ(regular, full_width));
    REQUIRE(oversized.size() == full_width.size());
    for (size_t i = 0; i < full_width.size(); ++i)
        REQUIRE_THAT((oversized[i] - full_width[i]).norm(), Catch::Matchers::WithinAbs(0., 0.01));
}

TEST_CASE("Sandwich wall order limits inward wipe to half the outer wall width", "[Wipe][InwardWallOrder][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const bool wipe_on_loops = GENERATE(false, true);
    const auto [outer_width, distance, limited] = GENERATE(table<const char *, const char *, bool>({
        {"0", "25%", false}, {"0", "50%", true}, {"0", "50.1%", true}, {"0", "100%", true},
        {"0.4", "0.15", false}, {"0.4", "0.21", true}, {"0.6", "0.21", false}, {"0.6", "0.4", true}
    }));
    CAPTURE(wall_generator, wipe_on_loops, outer_width, distance);
    DynamicPrintConfig regular = wipe_config(
        wall_generator, false, "50%", "10%", wipe_on_loops, "3", "inner-outer-inner wall");
    regular.set_deserialize_strict({{"outer_wall_line_width", outer_width}, {"retraction_minimum_travel", "0"}});
    DynamicPrintConfig inward = regular;
    inward.set_deserialize_strict({{"wipe_inward", "1"}});
    const auto regular_paths = wipe_destinations(slice({make_cube(10., 10., 1.)}, regular));
    const auto half_width_paths = wipe_destinations(slice({make_cube(10., 10., 1.)}, inward));
    inward.set_deserialize_strict({{"wipe_inward_distance", distance}});
    const auto requested_paths = wipe_destinations(slice({make_cube(10., 10., 1.)}, inward));
    REQUIRE_FALSE(regular_paths.empty());
    REQUIRE_FALSE(half_width_paths.empty());
    REQUIRE_FALSE(requested_paths.empty());
    // Oversized requests retain the inward wipe instead of falling back to the
    // regular path. The same 0.21 mm request reaches the limit for a 0.4 mm
    // wall but remains below it for a 0.6 mm wall, using actual extrusion widths.
    REQUIRE(trajectories_differ(regular_paths, half_width_paths));
    CHECK(trajectories_differ(half_width_paths, requested_paths) == !limited);
}

TEST_CASE("Inward wipe is not applied without an adjacent wall", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const char *wall_sequence = GENERATE("inner wall/outer wall", "outer wall/inner wall", "inner-outer-inner wall");
    INFO("wall generator: " << wall_generator << ", wall sequence: " << wall_sequence);

    const std::vector<Vec2d> regular = wipe_destinations(slice({make_cube(10., 10., 1.)},
        wipe_config(wall_generator, false, "50%", "10%", false, "1", wall_sequence)));
    const std::vector<Vec2d> inward = wipe_destinations(slice({make_cube(10., 10., 1.)},
        wipe_config(wall_generator, true, "50%", "10%", false, "1", wall_sequence)));

    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(trajectories_differ(regular, inward));
}

TEST_CASE("Inward wipe uses an alternate extra wall when the configured wall count is one", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    const DynamicPrintConfig regular_config = wipe_config(
        wall_generator, false, "50%", "10%", false, "1", "inner wall/outer wall", true, "15%");
    const DynamicPrintConfig inward_config = wipe_config(
        wall_generator, true, "50%", "10%", false, "1", "inner wall/outer wall", true, "15%");
    const std::vector<Vec2d> regular = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, regular_config));
    const std::vector<Vec2d> inward = wipe_destinations(
        slice({make_cube(10., 10., 1.)}, inward_config));

    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(inward.empty());
    REQUIRE(trajectories_differ(regular, inward));
}

TEST_CASE("Outer wall first limits inward wipe to half the outer wall width", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    INFO("wall generator: " << wall_generator);

    // The adjacent inner wall is printed after the outer wall. It still sets the
    // inward side, but only the outer bead's own inner half is available.
    const auto destinations = [wall_generator](bool wipe_inward, const char *distance) {
        DynamicPrintConfig config = wipe_config(
            wall_generator, wipe_inward, distance, "10%", false, "2", "outer wall/inner wall");
        // Wipe after every outer wall, including the short travel to its inner wall.
        config.set_deserialize_strict({{"retraction_minimum_travel", "0"}});
        return wipe_destinations(slice({make_cube(10., 10., 1.)}, config));
    };
    const std::vector<Vec2d> regular = destinations(false, "50%");
    const std::vector<Vec2d> half_width = destinations(true, "50%");

    REQUIRE_FALSE(regular.empty());
    REQUIRE_FALSE(half_width.empty());
    REQUIRE(trajectories_differ(regular, half_width));
    CHECK_FALSE(trajectories_differ(half_width, destinations(true, "100%")));
}

TEST_CASE("Wipe on loops preserves the corner move with inward wipe disabled", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const char *nozzle_diameter = GENERATE("0.4", "0.8");
    const char *comments = GENERATE("0", "1");
    CAPTURE(comments);
    INFO("wall generator: " << wall_generator << ", nozzle diameter: " << nozzle_diameter);
    // A closed square gives a 90-degree material-side corner at the seam.
    DynamicPrintConfig config = wipe_config(wall_generator, false, "50%", "0", true);
    config.set_deserialize_strict({{"nozzle_diameter", nozzle_diameter}, {"seam_position", "nearest"},
                                   {"gcode_comments", comments}});
    const std::string output = slice({make_cube(10., 10., 1.)}, config);
    const auto &role_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    const auto &wipe_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    ExtrusionRole role = erNone;
    std::vector<Vec2d> loop;
    bool after_extrusion = false;
    size_t moves = 0;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.comment().find(role_tag) == 0) {
            role = ExtrusionEntity::string_to_role(line.comment().substr(role_tag.size()));
            loop.clear();
            after_extrusion = false;
        }
        if (line.comment().find(wipe_tag) == 0)
            after_extrusion = false;
        if (role != erExternalPerimeter)
            return;
        if (line.extruding(self) && line.dist_XY(self) > EPSILON) {
            if (loop.empty())
                loop.emplace_back(self.x(), self.y());
            loop.emplace_back(line.new_X(self), line.new_Y(self));
            after_extrusion = true;
            return;
        }
        // The loop move is the first non-extruding XY move after the external
        // wall and before the reserved wipe marker, regardless of comment text.
        if (!after_extrusion || line.dist_XY(self) <= EPSILON)
            return;
        after_extrusion = false;

        ++moves;
        INFO("layer Z: " << self.z());
        REQUIRE(loop.size() >= 4);
        const Vec2d seam = loop.front();
        REQUIRE_THAT((loop.back() - seam).norm(), Catch::Matchers::WithinAbs(0., 0.003));
        const Vec2d outgoing = (loop[1] - seam).normalized();
        const Vec2d into_corner = (loop[loop.size() - 2] - seam).normalized();
        REQUIRE_THAT(outgoing.dot(into_corner), Catch::Matchers::WithinAbs(0., 0.01));
        const Vec2d move = Vec2d(line.new_X(self), line.new_Y(self)) - seam;
        // The legacy corner move is 20% of the nozzle diameter, turned 30 degrees
        // from the outgoing edge into the square. Check both components independently.
        const double distance = 0.2 * std::stod(nozzle_diameter);
        CHECK_THAT(move.dot(outgoing), Catch::Matchers::WithinAbs(distance * std::sqrt(3.) / 2., 0.003));
        CHECK_THAT(move.dot(into_corner), Catch::Matchers::WithinAbs(distance / 2., 0.003));
    });
    REQUIRE(moves == 5);
}

TEST_CASE("Inward wipe remains valid after wipe on loops moves the nozzle", "[Wipe][Regression]")
{
    const char *wall_generator = GENERATE("classic", "arachne");
    const char *comments = GENERATE("0", "1");
    CAPTURE(comments);
    INFO("wall generator: " << wall_generator);

    DynamicPrintConfig config = wipe_config(wall_generator, false, "50%", "10%", true);
    config.set_deserialize_strict({{"gcode_comments", comments}});
    const std::string loop_move = slice({make_cube(10., 10., 1.)}, config);
    config.set_deserialize_strict({{"wipe_inward", "1"}});
    const std::string combined = slice({make_cube(10., 10., 1.)}, config);
    config.set_deserialize_strict({{"wipe_on_loops", "0"}});
    const std::string inward_only = slice({make_cube(10., 10., 1.)}, config);

    for (const std::string *output : {&loop_move, &combined}) {
        INFO("wipe_inward: " << (output == &combined));
        std::map<double, std::vector<Vec2d>> loop_moves_by_layer;
        const auto &role_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
        const auto &wipe_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
        ExtrusionRole role = erNone;
        bool after_extrusion = false;
        GCodeReader parser;
        parser.apply_config(config);
        parser.parse_buffer(*output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
            if (line.comment().find(role_tag) == 0) {
                role = ExtrusionEntity::string_to_role(line.comment().substr(role_tag.size()));
                after_extrusion = false;
            }
            if (line.comment().find(wipe_tag) == 0)
                after_extrusion = false;
            if (role != erExternalPerimeter || line.dist_XY(self) <= EPSILON)
                return;
            if (line.extruding(self)) {
                after_extrusion = true;
            } else if (after_extrusion) {
                loop_moves_by_layer[line.new_Z(self)].emplace_back(line.new_X(self), line.new_Y(self));
                after_extrusion = false;
            }
        });

        // The 1 mm cube at 0.2 mm layer height has one external loop on each of five layers.
        const auto trajectories = wipe_trajectories(*output);
        REQUIRE(loop_moves_by_layer.size() == 5);
        for (size_t layer = 1; layer <= 5; ++layer) {
            const double z = layer * 0.2;
            const auto moves = std::find_if(loop_moves_by_layer.begin(), loop_moves_by_layer.end(),
                [z](const auto &entry) { return std::abs(entry.first - z) < 0.001; });
            REQUIRE(moves != loop_moves_by_layer.end());
            REQUIRE(moves->second.size() == 1);
            const auto wipe = std::find_if(trajectories.begin(), trajectories.end(), [&](const WipeTrajectory &trajectory) {
                return std::abs(trajectory.z - z) < 0.001 &&
                       (trajectory.start - moves->second.front()).norm() < 0.001;
            });
            REQUIRE(wipe != trajectories.end());
            // The configured 2 mm wipe must be measured from the inward move's
            // endpoint, including when wipe_inward is off (set_last_pos regression).
            CHECK_THAT(trajectory_length(*wipe), Catch::Matchers::WithinAbs(2., 0.003));
        }
    }

    const std::vector<WipeTrajectory> combined_trajectories = wipe_trajectories(combined);
    const std::vector<WipeTrajectory> inward_trajectories = wipe_trajectories(inward_only);
    REQUIRE_FALSE(combined_trajectories.empty());
    REQUIRE(combined_trajectories.size() == inward_trajectories.size());
    REQUIRE(trajectories_differ(wipe_destinations(combined), wipe_destinations(loop_move)));

    bool start_changed = false;
    for (size_t i = 0; i < combined_trajectories.size(); ++i) {
        start_changed = start_changed ||
            (combined_trajectories[i].start - inward_trajectories[i].start).norm() > 0.01;
        REQUIRE_THAT(trajectory_length(combined_trajectories[i]),
                     Catch::Matchers::WithinAbs(trajectory_length(inward_trajectories[i]), 0.01));
    }
    REQUIRE(start_changed);
}

namespace {

// Non-Bambu (WipeTower2) two-filament plate. Cone angle stays in the config for every
// wall type, but only a cone wall prints or reserves the cone.
DynamicPrintConfig cone_reservation_config(const char *wall_type, const char *cone_angle)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // Edge: laid out with Orca's old flush_multiplier default (0.3; 1.0 since the per-printer multiplier).
    config.set_key_value("flush_multiplier", new ConfigOptionFloat(0.3));
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values           = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values            = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values             = {0.4, 0.4};
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.set_key_value("printer_model", new ConfigOptionString("Snapmaker U1"));
    config.set_deserialize_strict({
        {"wipe_tower_wall_type",       wall_type},
        {"wipe_tower_cone_angle",      cone_angle},
        {"wipe_tower_x",               "30"},
        {"wipe_tower_y",               "80"},
        {"prime_tower_width",          "35"},
        {"prime_tower_brim_width",     "3"},
        {"layer_height",               "0.3"},
        {"initial_layer_print_height", "0.3"},
        {"skirt_loops",                "1"},
        {"brim_type",                  "no_brim"},
        {"enable_support",             "0"},
        {"gcode_comments",             "1"},
        {"machine_end_gcode",          ""},
        {"machine_start_gcode",
         "MIN={first_layer_print_min[0]},{first_layer_print_min[1]}\n"
         "MAX={first_layer_print_max[0]},{first_layer_print_max[1]}\n"},
    });
    return config;
}

// A 120 mm object makes the tower tall enough that a 30 degree cone reaches the
// thin plate in front of it. Positions are instance offsets so arrange_objects
// is not used (Edge's init_print would move them).
void load_tall_and_plate(Print &print, Model &model, const DynamicPrintConfig &config)
{
    ModelObject *tall = model.add_object();
    tall->name        = "tall.stl";
    tall->add_volume(make_cube(20., 20., 120.));
    tall->add_instance()->set_offset(Vec3d(150., 150., 0.));
    tall->ensure_on_bed();

    ModelObject *plate = model.add_object();
    plate->name        = "plate.stl";
    plate->add_volume(make_cube(30., 32., 2.));
    plate->add_instance()->set_offset(Vec3d(40., 30., 0.));
    plate->ensure_on_bed();
    plate->volumes.front()->config.set("extruder", 2);

    // The wipe tower only rises as far as the last layer with a tool change, so a tall
    // second-extruder pillar keeps changing tools up to the top of the tall object.
    ModelObject *pillar = model.add_object();
    pillar->name        = "pillar.stl";
    pillar->add_volume(make_cube(6., 6., 120.));
    pillar->add_instance()->set_offset(Vec3d(150., 185., 0.));
    pillar->ensure_on_bed();
    pillar->volumes.front()->config.set("extruder", 2);

    print.apply(model, config);
    print.set_status_silent();
}

std::string gcode_line_starting(const std::string &gcode, const char *prefix)
{
    const size_t pos = gcode.find(prefix);
    REQUIRE(pos != std::string::npos);
    const size_t end = gcode.find('\n', pos);
    return gcode.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

} // namespace

TEST_CASE("Only a cone wall gives the wipe tower a stabilization cone", "[Wipe][WipeTower]")
{
    const char *wall_type = GENERATE("rectangle", "rib", "cone");
    INFO("wall type " << wall_type);

    DynamicPrintConfig config = cone_reservation_config(wall_type, "30");
    Print              print;
    Model              model;
    load_tall_and_plate(print, model, config);
    print.process();
    REQUIRE(print.has_wipe_tower());
    REQUIRE_FALSE(print.is_BBL_printer());

    const BoundingBox footprint(print.first_layer_wipe_tower_corners());
    REQUIRE(footprint.defined);
    const double plate_max_y = 30. + 32.;
    INFO("tower depth " << print.wipe_tower_data().depth << ", footprint min y " << unscaled(footprint.min.y())
                        << ", max y " << unscaled(footprint.max.y()));
    if (std::string(wall_type) == "cone") {
        CHECK(unscaled(footprint.min.y()) < plate_max_y);
        CHECK(print.get_conflict_result().has_value());
    } else {
        CHECK(unscaled(footprint.min.y()) > plate_max_y);
        CHECK_FALSE(print.get_conflict_result().has_value());
    }
}

TEST_CASE("A non-cone wall ignores wipe_tower_cone_angle in the first-layer footprint and G-code", "[Wipe][WipeTower]")
{
    const char *wall_type = GENERATE("rectangle", "rib");
    INFO("wall type " << wall_type);

    auto slice_case = [](const char *wall, const char *cone_angle) {
        DynamicPrintConfig config = cone_reservation_config(wall, cone_angle);
        Print              print;
        Model              model;
        load_tall_and_plate(print, model, config);
        const std::string gcode = Test::gcode(print);
        REQUIRE(print.has_wipe_tower());
        return std::make_tuple(BoundingBox(print.first_layer_wipe_tower_corners()),
                               gcode_line_starting(gcode, "MIN="),
                               gcode_line_starting(gcode, "MAX="),
                               print.get_conflict_result().has_value());
    };

    const auto [box_30, min_30, max_30, conflict_30] = slice_case(wall_type, "30");
    const auto [box_0, min_0, max_0, conflict_0]     = slice_case(wall_type, "0");
    REQUIRE(box_30.defined);
    REQUIRE(box_0.defined);
    CHECK(box_30.min == box_0.min);
    CHECK(box_30.max == box_0.max);
    CHECK(min_30 == min_0);
    CHECK(max_30 == max_0);
    CHECK_FALSE(conflict_30);
    CHECK_FALSE(conflict_0);
}

TEST_CASE("A cone wall's first-layer footprint grows with the cone angle", "[Wipe][WipeTower]")
{
    auto slice_case = [](const char *cone_angle) {
        DynamicPrintConfig config = cone_reservation_config("cone", cone_angle);
        Print              print;
        Model              model;
        load_tall_and_plate(print, model, config);
        const std::string gcode = Test::gcode(print);
        REQUIRE(print.has_wipe_tower());
        return std::make_tuple(BoundingBox(print.first_layer_wipe_tower_corners()),
                               gcode_line_starting(gcode, "MIN="),
                               gcode_line_starting(gcode, "MAX="));
    };

    const auto [box_30, min_30, max_30] = slice_case("30");
    const auto [box_0, min_0, max_0]    = slice_case("0");
    REQUIRE(box_30.defined);
    REQUIRE(box_0.defined);
    CHECK(unscaled(box_30.min.y()) < unscaled(box_0.min.y()));
    // The plate and the tower's own corners still set the -X / -Y corner of the print hull, and the objects at
    // Y 150-190 set +Y / +X, so the cone (which grows toward the plate inside that hull) leaves both G-code
    // lines unchanged here; the footprint above is what the cone changes.
    CHECK(min_30 == min_0);
    CHECK(max_30 == max_0);
}

namespace {

// One mesh of several boxes, each given by two opposite corners in mm. Boxes that are to be one body overlap.
TriangleMesh boxes(std::initializer_list<std::array<double, 6>> corners)
{
    indexed_triangle_set all;
    for (const std::array<double, 6> &c : corners) {
        indexed_triangle_set box = its_make_cube(c[3] - c[0], c[4] - c[1], c[5] - c[2]);
        for (stl_vertex &v : box.vertices)
            v += Vec3f(float(c[0]), float(c[1]), float(c[2]));
        its_merge(all, box);
    }
    return TriangleMesh(std::move(all));
}

// A plate 40 mm by 16 mm and 1 mm high with three square holes of 8 mm in a row, turned about Z.
TriangleMesh plate_with_square_holes(double degrees)
{
    TriangleMesh plate = boxes({
        {0., 0., 0., 40., 4., 1.},
        {0., 12., 0., 40., 16., 1.},
        {0., 0., 0., 4., 16., 1.},
        {12., 0., 0., 16., 16., 1.},
        {24., 0., 0., 28., 16., 1.},
        {36., 0., 0., 40., 16., 1.},
    });
    plate.rotate_z(float(degrees * M_PI / 180.));
    return plate;
}

// A cross of two bars 24 mm by 8 mm, 1 mm high, turned about Z: an outline with four inside corners.
TriangleMesh cross(double degrees)
{
    TriangleMesh out = boxes({
        {0., 8., 0., 24., 16., 1.},
        {8., 0., 0., 16., 24., 1.},
    });
    out.rotate_z(float(degrees * M_PI / 180.));
    return out;
}

// The moves made in to an outer wall's start from inside the part (wipe_before_external_loop), by layer.
struct Approaches
{
    std::vector<int> by_layer;
    // How far each goes, in mm, and whether any of them has an E word.
    std::vector<double> lengths;
    bool                extrudes = false;
};

Approaches approaches(const std::string &gcode)
{
    Approaches  out;
    GCodeReader parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.raw().rfind(";LAYER_CHANGE", 0) == 0)
            out.by_layer.push_back(0);
        else if (line.comment().find("move inwards before retraction/seam") != std::string_view::npos && line.dist_XY(self) > EPSILON) {
            REQUIRE_FALSE(out.by_layer.empty());
            ++out.by_layer.back();
            out.lengths.push_back(line.dist_XY(self));
            out.extrudes |= line.has_e();
        }
    });
    return out;
}

DynamicPrintConfig approach_config(const char *wall_generator, const char *wall_loops, bool wipe_before_external_loop)
{
    DynamicPrintConfig config = wipe_config(wall_generator, false, "50%", "10%", false, wall_loops);
    config.set_deserialize_strict({{"wipe_before_external_loop", wipe_before_external_loop ? "1" : "0"}});
    return config;
}

// How many wipes are made while each of two tools is the one in use.
std::array<int, 2> wipes_by_tool(const std::string &gcode)
{
    const std::string &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    std::array<int, 2> out{0, 0};
    int                tool = -1;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (line.size() >= 2 && line[0] == 'T' && (line[1] == '0' || line[1] == '1') &&
            (line.size() == 2 || line[2] == ' ' || line[2] == '\r' || line[2] == ';'))
            tool = line[1] - '0';
        else if (tool >= 0 && line.find(start_tag) != std::string::npos)
            ++out[size_t(tool)];
    }
    return out;
}

// Two cubes of 10 mm, 1 mm high, the first printed with the first filament and the second with the second.
std::string slice_two_filaments(const char *wipe)
{
    DynamicPrintConfig config = wipe_config("classic", true);
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.set_deserialize_strict({
        {"nozzle_diameter", "0.4,0.4"},
        {"single_extruder_multi_material", "0"},
        {"enable_prime_tower", "0"},
        {"skirt_loops", "0"},
        {"wipe", wipe},
        {"wipe_distance", "2,2"},
        {"retraction_length", "0.8,0.8"},
        {"retraction_minimum_travel", "0,0"},
    });

    Print print;
    Model model;
    for (int tool = 1; tool <= 2; ++tool) {
        ModelObject *object = model.add_object();
        object->name        = "cube-" + std::to_string(tool) + ".stl";
        object->add_volume(make_cube(10., 10., 1.));
        object->add_instance()->set_offset(Vec3d(60. + 30. * tool, 60., 0.));
        object->ensure_on_bed();
        object->volumes.front()->config.set("extruder", tool);
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return gcode(print);
}

} // namespace

// wipe_before_external_loop comes at an outer wall from a point inside the part, a nozzle's width from where the
// wall starts, if there is another wall beside that point to bring the filament forward over. The wall itself
// was looked for there as well, strictly nearer than the nozzle's width, and at a corner of a square hole the
// point is exactly that far from it: found or not by how the point's coordinates came out rounded.
TEST_CASE("An outer wall round a square hole is come at from inside the part however the part is turned",
          "[Wipe][WipeBeforeExternalLoop][Regression]")
{
    const char  *wall_generator = GENERATE("classic", "arachne");
    const double degrees        = GENERATE(0., 5., 15., 20., 30., 37., 45., 60., 75., 90.);
    CAPTURE(wall_generator, degrees);

    // One outline and three holes: four outer walls a layer, each with an inner wall behind it.
    const Approaches made = approaches(slice({plate_with_square_holes(degrees)}, approach_config(wall_generator, "2", true)));
    CHECK(made.by_layer == std::vector<int>(5, 4));
    // Each ends where its wall starts, a nozzle's width (the walls are wider) from where it began, and lays nothing.
    for (const double length : made.lengths)
        CHECK_THAT(length, Catch::Matchers::WithinAbs(0.4, 2e-3));
    CHECK_FALSE(made.extrudes);
}

// The same at an inside corner of the outline, where a seam is put by choice.
TEST_CASE("An outer wall that starts in an inside corner of the outline is come at from inside the part",
          "[Wipe][WipeBeforeExternalLoop][Regression]")
{
    const char  *wall_generator = GENERATE("classic", "arachne");
    const double degrees        = GENERATE(0., 5., 15., 20., 30., 37., 45., 60., 75., 90.);
    CAPTURE(wall_generator, degrees);

    const Approaches made = approaches(slice({cross(degrees)}, approach_config(wall_generator, "2", true)));
    CHECK(made.by_layer == std::vector<int>(5, 1));
    for (const double length : made.lengths)
        CHECK_THAT(length, Catch::Matchers::WithinAbs(0.4, 2e-3));
    CHECK_FALSE(made.extrudes);
}

TEST_CASE("An outer wall with no wall behind it is not come at from inside the part", "[Wipe][WipeBeforeExternalLoop][Regression]")
{
    const char  *wall_generator = GENERATE("classic", "arachne");
    const double degrees        = GENERATE(0., 5., 15., 20., 30., 37., 45., 60., 75., 90.);
    CAPTURE(wall_generator, degrees);

    // With one wall the region still holds four loops, none of them beside another's point.
    const TriangleMesh plate = plate_with_square_holes(degrees);
    CHECK(approaches(slice({plate}, approach_config(wall_generator, "1", true))).by_layer == std::vector<int>(5, 0));
    // And none where it is not asked for.
    CHECK(approaches(slice({plate}, approach_config(wall_generator, "2", false))).by_layer == std::vector<int>(5, 0));
}

// The path the inward wipe makes is used by the retract, which asks the filament in use for its own `wipe`.
// (Before Orca #17160 was ported, in #879, the inward wipe was made at once after an outer wall wherever any
// filament of the print had `wipe` on.)
TEST_CASE("A filament with wipe off is not wiped inward beside one with it on", "[Wipe][Regression]")
{
    const std::array<int, 2> both   = wipes_by_tool(slice_two_filaments("1,1"));
    const std::array<int, 2> first  = wipes_by_tool(slice_two_filaments("1,0"));
    const std::array<int, 2> second = wipes_by_tool(slice_two_filaments("0,1"));
    CAPTURE(both, first, second);

    CHECK(both[0] > 0);
    CHECK(both[1] > 0);
    CHECK(first[0] == both[0]);
    CHECK(first[1] == 0);
    CHECK(second[0] == 0);
    CHECK(second[1] == both[1]);
}

namespace {

// A 20 mm cube in filament 1 at `cube_pos` and a pillar in filament 2, both relative to the plate at `plate_origin`.
// Positions are instance offsets, as in load_tall_and_plate().
void load_cube_and_pillar(Print &print, Model &model, const DynamicPrintConfig &config, const Vec3d &plate_origin, const Vec3d &cube_pos)
{
    ModelObject *cube = model.add_object();
    cube->name        = "cube.stl";
    cube->add_volume(make_cube(20., 20., 10.));
    cube->add_instance()->set_offset(plate_origin + cube_pos);
    cube->ensure_on_bed();

    ModelObject *pillar = model.add_object();
    pillar->name        = "pillar.stl";
    pillar->add_volume(make_cube(6., 6., 10.));
    pillar->add_instance()->set_offset(plate_origin + Vec3d(150., 185., 0.));
    pillar->ensure_on_bed();
    pillar->volumes.front()->config.set("extruder", 2);

    print.set_plate_origin(plate_origin);
    print.apply(model, config);
    print.set_status_silent();
}

} // namespace

// Orca #17681: the Type 2 tower's stand-in for the conflict check stayed on the first plate.
TEST_CASE("The conflict check finds a Type 2 tower under an object on every plate", "[Wipe][WipeTower][Regression]")
{
    for (const double plate_offset : { 0., 300. }) {
        INFO("plate offset " << plate_offset);
        const DynamicPrintConfig config = cone_reservation_config("rectangle", "0");
        Print print;
        Model model;
        // The tower is at (30, 80) on the plate and 35 mm wide; the cube stands on it.
        load_cube_and_pillar(print, model, config, Vec3d(plate_offset, plate_offset, 0.), Vec3d(35., 85., 0.));
        print.process();
        REQUIRE(print.has_wipe_tower());
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type2);
        CHECK(print.get_conflict_result().has_value());
    }
}

namespace {

struct TowerBlockSlice
{
    bool  conflict = false;
    bool  with_tower = false;
    Vec2d min, max; // the tower's wall in the tower's own frame
    double brim = 0.; // from the wall to the brim's outermost line
};

// Two filaments, a tower with its corner at (80, 80) and, unless its size is zero, a block standing with its corner at `at`.
TowerBlockSlice slice_block_at_tower(const std::string &type, const std::string &wall, const std::string &rotation, const Vec2d &at, const Vec2d &size)
{
    DynamicPrintConfig config = cone_reservation_config(wall.c_str(), "0");
    config.set_deserialize_strict({ { "wipe_tower_type", type }, { "wipe_tower_x", "80" }, { "wipe_tower_rotation_angle", rotation } });
    Print print;
    Model model;
    if (size.x() > 0.) {
        ModelObject *block = model.add_object();
        block->name        = "block.stl";
        block->add_volume(make_cube(size.x(), size.y(), 8.));
        block->add_instance()->set_offset(Vec3d(at.x(), at.y(), 0.));
        block->ensure_on_bed();
    }
    load_cube_and_pillar(print, model, config, Vec3d::Zero(), Vec3d(100., 20., 0.));
    print.process();
    REQUIRE(print.has_wipe_tower());
    REQUIRE(print.wipe_tower_type() == (type == "type1" ? WipeTowerType::Type1 : WipeTowerType::Type2));

    TowerBlockSlice out;
    out.conflict = print.get_conflict_result().has_value();
    if (out.conflict)
        out.with_tower = print.get_conflict_result()->_objName1 == "WipeTower" && print.get_conflict_result()->_objName2 == "block.stl";
    out.min = Vec2d::Zero();
    out.max = Vec2d(print.wipe_tower_data().width, print.wipe_tower_data().depth);
    if (const auto &walls = print.get_fake_wipe_tower().outer_wall; ! walls.empty()) {
        const BoundingBox bbox = get_extents(walls.rbegin()->second.front());
        out.min = unscaled(bbox.min);
        out.max = unscaled(bbox.max);
    }
    if (const auto &walls = print.get_fake_wipe_tower().conflict_wall; ! walls.empty())
        out.brim = std::max(0., - unscaled(get_extents(walls.begin()->second).min.x()));
    return out;
}

} // namespace

TEST_CASE("The conflict check finds an object in the prime tower whatever its wall", "[Wipe][WipeTower][Regression]")
{
    const auto [type, wall] = GENERATE(table<std::string, std::string>({
        { "type1", "rectangle" }, { "type1", "cone" }, { "type1", "rib" }, { "type2", "rectangle" }, { "type2", "rib" } }));
    CAPTURE(type, wall);
    const TowerBlockSlice alone = slice_block_at_tower(type, wall, "0", Vec2d::Zero(), Vec2d::Zero());
    CHECK_FALSE(alone.conflict);
    const Vec2d corner(80., 80.);
    const Vec2d centre = corner + 0.5 * (alone.min + alone.max);
    CAPTURE(alone.min, alone.max);
    REQUIRE((alone.max - alone.min).minCoeff() > 6.);

    // Wholly inside, then through the left wall.
    const TowerBlockSlice inside = slice_block_at_tower(type, wall, "0", centre - Vec2d(2., 2.), Vec2d(4., 4.));
    CHECK(inside.conflict);
    CHECK(inside.with_tower);
    const TowerBlockSlice across = slice_block_at_tower(type, wall, "0", Vec2d(corner.x() + alone.min.x() - 5., centre.y() - 2.), Vec2d(10., 4.));
    CHECK(across.conflict);
    CHECK(across.with_tower);
}

TEST_CASE("An object beside a Type 1 tower without ribs has a conflict with it only on its brim", "[Wipe][WipeTower][Regression]")
{
    const std::string     wall  = GENERATE(as<std::string>{}, "rectangle", "cone");
    const TowerBlockSlice alone = slice_block_at_tower("type1", wall, "0", Vec2d::Zero(), Vec2d::Zero());
    CHECK_FALSE(alone.conflict);
    CHECK(alone.brim > 2.);
    CHECK(alone.brim < 4.);
    // Against the tower's wall, on the 3 mm brim, and less than a line clear of the brim.
    for (const double gap : { 0., 1., alone.brim + 0.3 }) {
        CAPTURE(wall, gap);
        const bool  on_brim = gap < 2.;
        const Vec2d size(10., 10.);
        for (const Vec2d &at : { Vec2d(80. - gap - size.x(), 80.), Vec2d(80. + alone.max.x() + gap, 80.), Vec2d(80., 80. - gap - size.y()),
                                 Vec2d(80., 80. + alone.max.y() + gap) }) {
            CAPTURE(at);
            const TowerBlockSlice both = slice_block_at_tower("type1", wall, "0", at, size);
            CHECK(both.conflict == on_brim);
            CHECK(both.with_tower == on_brim);
        }
    }
}

TEST_CASE("The conflict check finds a turned Type 2 tower where it prints", "[Wipe][WipeTower][Regression]")
{
    const TowerBlockSlice alone  = slice_block_at_tower("type2", "rectangle", "90", Vec2d::Zero(), Vec2d::Zero());
    const Vec2d           centre = 0.5 * (alone.min + alone.max);
    // Turned a quarter about its corner: (x, y) prints at (-y, x).
    const Vec2d           size(4., 4.);
    CHECK(slice_block_at_tower("type2", "rectangle", "90", Vec2d(80. - centre.y(), 80. + centre.x()) - 0.5 * size, size).with_tower);
    CHECK_FALSE(slice_block_at_tower("type2", "rectangle", "90", Vec2d(80. + centre.x(), 80. + centre.y()) - 0.5 * size, size).conflict);
}

namespace {

struct TowerPart
{
    Vec3d size;
    Vec3d pos;
};

// A Type 2 tower with its corner at (100, 80) and, if any, an object "part.stl" of the given boxes. Two more objects change
// the filament on every layer up to z 10.
struct Type2TowerPrint
{
    Print print;
    Model model;

    Type2TowerPrint(const std::string &wall, const std::string &rotation, const std::string &brim, const std::vector<TowerPart> &part,
                    std::initializer_list<ConfigBase::SetDeserializeItem> options = {})
    {
        // A cone wide enough to stand out of a tower of this height.
        DynamicPrintConfig config = cone_reservation_config(wall.c_str(), "90");
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" }, { "wipe_tower_x", "100" }, { "wipe_tower_rotation_angle", rotation },
                                        { "prime_tower_brim_width", brim }, { "skirt_loops", "0" } });
        config.set_deserialize_strict(options);
        if (! part.empty()) {
            ModelObject *object = model.add_object();
            object->name        = "part.stl";
            const Vec3d origin  = part.front().pos;
            for (const TowerPart &box : part) {
                TriangleMesh mesh = make_cube(box.size.x(), box.size.y(), box.size.z());
                const Vec3d  move = box.pos - origin;
                mesh.translate(float(move.x()), float(move.y()), float(move.z()));
                object->add_volume(mesh);
            }
            object->add_instance()->set_offset(origin);
        }
        load_cube_and_pillar(print, model, config, Vec3d::Zero(), Vec3d(10., 20., 0.));
    }

    void process()
    {
        print.process();
        REQUIRE(print.has_wipe_tower());
        REQUIRE(print.wipe_tower_type() == WipeTowerType::Type2);
    }

    bool conflict()
    {
        this->process();
        const ConflictResultOpt &result = print.get_conflict_result();
        if (result.has_value()) {
            CHECK(result->_objName1 == "WipeTower");
            CHECK(result->_objName2 == "part.stl");
        }
        return result.has_value();
    }

    // The tower's wall on the first layer, without its brim, or the brim's outer loop, on the plate.
    Polygon first_layer_outline(bool brim) const
    {
        REQUIRE_FALSE(print.get_fake_wipe_tower().conflict_wall.empty());
        Polygons loops;
        for (const Polyline &loop : print.get_fake_wipe_tower().conflict_wall.begin()->second)
            loops.emplace_back(loop.points);
        std::sort(loops.begin(), loops.end(), [](const Polygon &a, const Polygon &b) { return std::abs(a.area()) < std::abs(b.area()); });
        Polygon outline = brim ? loops.back() : loops.front();
        outline.rotate(Geometry::deg2rad(print.config().wipe_tower_rotation_angle.value));
        outline.translate(Point::new_scale(100., 80.));
        return outline;
    }
};

// The box around everything the G-code extrudes for a role ("Prime tower", "Brim"), per z in 1/100 mm.
std::map<int, BoundingBoxf> extruded_boxes(const std::string &gcode, const std::string &role)
{
    std::map<int, BoundingBoxf> boxes;
    const std::string           tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    bool                        in_role = false;
    GCodeReader                 reader;
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string comment(line.comment());
        if (comment.rfind(tag, 0) == 0)
            in_role = comment.substr(tag.size()) == role;
        else if (in_role && line.extruding(self) && line.dist_XY(self) > EPSILON) {
            BoundingBoxf &box = boxes[int(std::lround(100. * self.z()))];
            box.merge(Vec2d(self.x(), self.y()));
            box.merge(Vec2d(line.new_X(self), line.new_Y(self)));
        }
    });
    return boxes;
}

} // namespace

TEST_CASE("The conflict check sees a Type 2 tower where the G-code prints it, on every layer", "[Wipe][WipeTower][ConflictChecker][Regression]")
{
    const std::string wall     = GENERATE(as<std::string>{}, "rectangle", "rib", "cone");
    const std::string rotation = GENERATE(as<std::string>{}, "0", "30");
    const std::string brim     = GENERATE(as<std::string>{}, "0", "3");
    CAPTURE(wall, rotation, brim);

    Type2TowerPrint                   tower(wall, rotation, brim, {});
    const std::map<int, BoundingBoxf> printed = extruded_boxes(Test::gcode(tower.print), "Prime tower");
    REQUIRE(tower.print.wipe_tower_type() == WipeTowerType::Type2);
    CHECK(printed.size() > 30);

    std::map<int, BoundingBoxf> checked;
    for (const auto &[z, loops] : tower.print.get_fake_wipe_tower().conflict_wall)
        for (Polyline loop : loops) {
            loop.rotate(Geometry::deg2rad(std::stod(rotation)));
            for (const Point &p : loop.points)
                checked[int(std::lround(100. * z))].merge(unscaled(p) + Vec2d(100., 80.));
        }
    // Only the last purge goes on top of the walls.
    REQUIRE_FALSE(checked.empty());
    CHECK(size_t(std::distance(printed.begin(), printed.upper_bound(checked.rbegin()->first))) == checked.size());
    for (const auto &[z, box] : printed) {
        if (z > checked.rbegin()->first)
            break;
        INFO("z " << z / 100.);
        REQUIRE(checked.count(z) == 1);
        CHECK((checked[z].min - box.min).cwiseAbs().maxCoeff() < 0.02);
        CHECK((checked[z].max - box.max).cwiseAbs().maxCoeff() < 0.02);
    }
}

TEST_CASE("The conflict check finds a part in a Type 2 tower with no brim and above its brim", "[Wipe][WipeTower][ConflictChecker][Regression]")
{
    const std::string wall = GENERATE(as<std::string>{}, "rectangle", "rib", "cone");
    const auto [rotation, brim] = GENERATE(table<std::string, std::string>({ { "0", "0" }, { "0", "3" }, { "30", "0" } }));
    CAPTURE(wall, rotation, brim);
    Type2TowerPrint alone(wall, rotation, brim, {});
    CHECK_FALSE(alone.conflict());
    const Vec2d       centre = unscaled(alone.first_layer_outline(false).centroid());
    const BoundingBox bbox   = get_extents(alone.first_layer_outline(true));
    const double      left   = unscaled(bbox.min.x());

    SECTION("standing in it") {
        CHECK(Type2TowerPrint(wall, rotation, brim, { { { 4., 4., 8. }, { centre.x() - 2., centre.y() - 2., 0. } } }).conflict());
    }
    SECTION("standing through its wall") {
        CHECK(Type2TowerPrint(wall, rotation, brim, { { { centre.x() - left + 5., 4., 8. }, { left - 5., centre.y() - 2., 0. } } }).conflict());
    }
    SECTION("an arm that reaches into it at z 4") {
        // The post stands clear of the brim.
        CHECK(Type2TowerPrint(wall, rotation, brim, { { { 6., 6., 8. }, { left - 8., centre.y() - 3., 0. } },
                                                      { { centre.x() - left + 8., 4., 4. }, { left - 8., centre.y() - 2., 4. } } }).conflict());
    }
    SECTION("an arm above it") {
        CHECK_FALSE(Type2TowerPrint(wall, rotation, brim, { { { 6., 6., 14. }, { left - 8., centre.y() - 3., 0. } },
                                                            { { centre.x() - left + 8., 4., 3. }, { left - 8., centre.y() - 2., 11. } } }).conflict());
    }
}

TEST_CASE("A part that stands clear of a Type 2 tower has no conflict with it", "[Wipe][WipeTower][ConflictChecker][Regression]")
{
    const std::string wall     = GENERATE(as<std::string>{}, "rectangle", "rib", "cone");
    const std::string rotation = GENERATE(as<std::string>{}, "0", "30");
    CAPTURE(wall, rotation);
    Type2TowerPrint alone(wall, rotation, "0", {});
    CHECK_FALSE(alone.conflict());
    const Polygon      outline = alone.first_layer_outline(false);
    const BoundingBoxf box(unscaled(get_extents(outline).min), unscaled(get_extents(outline).max));
    const Vec2d        centre = box.center();
    constexpr double   GAP    = 0.3; // less than a line between the part and the middle of the tower's wall

    SECTION("on each side") {
        const Vec2d side = GENERATE(Vec2d(-1., 0.), Vec2d(1., 0.), Vec2d(0., -1.), Vec2d(0., 1.));
        CAPTURE(side);
        const Vec2d corner = centre + side.cwiseProduct(0.5 * box.size() + Vec2d(5. + GAP, 5. + GAP)) - Vec2d(5., 5.);
        CHECK_FALSE(Type2TowerPrint(wall, rotation, "0", { { { 10., 10., 8. }, { corner.x(), corner.y(), 0. } } }).conflict());
    }
    SECTION("in a corner of the box around a turned tower") {
        if (rotation == "30") {
            // A small post in the box, outside the outline.
            int posts = 0;
            for (const Vec2d &corner : { Vec2d(box.min.x() + 0.5, box.min.y() + 0.5), Vec2d(box.max.x() - 3.5, box.min.y() + 0.5),
                                         Vec2d(box.min.x() + 0.5, box.max.y() - 3.5), Vec2d(box.max.x() - 3.5, box.max.y() - 3.5) }) {
                const Polygon post = Polygon::new_scale({ corner, corner + Vec2d(3., 0.), corner + Vec2d(3., 3.), corner + Vec2d(0., 3.) });
                if (! intersection(Polygons{ outline }, Polygons{ post }).empty())
                    continue;
                ++posts;
                CAPTURE(corner);
                CHECK_FALSE(Type2TowerPrint(wall, rotation, "0", { { { 3., 3., 8. }, { corner.x(), corner.y(), 0. } } }).conflict());
            }
            CHECK(posts > 0);
        }
    }
}

// The brim was left out where the tower would stand unturned, and printed over the turned one.
TEST_CASE("An object's brim leaves room for a turned Type 2 tower", "[Wipe][WipeTower][Brim][Regression]")
{
    const std::string rotation = GENERATE(as<std::string>{}, "0", "90");
    CAPTURE(rotation);
    Type2TowerPrint alone(std::string("rectangle"), rotation, "3", {});
    alone.process();
    const Polygon     tower = alone.first_layer_outline(true);
    const BoundingBox bbox  = get_extents(tower);
    // 2 mm left of the tower's brim, with a brim of its own of 6 mm.
    const Vec2d corner(unscaled(bbox.min.x()) - 12., unscaled(bbox.center().y()) - 5.);
    Type2TowerPrint both(std::string("rectangle"), rotation, "3", { { { 10., 10., 8. }, { corner.x(), corner.y(), 0. } } });
    ModelConfigObject &part_config = both.model.objects.front()->config;
    part_config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
    part_config.set_key_value("brim_width", new ConfigOptionFloat(6.));
    part_config.set_key_value("brim_object_gap", new ConfigOptionFloat(0.));
    DynamicPrintConfig config = both.print.full_print_config();
    both.print.apply(both.model, config);
    const std::map<int, BoundingBoxf> brims = extruded_boxes(Test::gcode(both.print), "Brim");
    REQUIRE(brims.size() == 1);
    CHECK_FALSE(both.print.get_conflict_result().has_value());
    // The brim goes all the way round on the far side and stops at the tower's outermost loop, give or take a line.
    CHECK(brims.begin()->second.min.x() < corner.x() - 5.);
    CHECK(brims.begin()->second.max.x() > corner.x() + 10.5);
    CHECK(brims.begin()->second.max.x() < unscaled(bbox.min.x()) + 0.45);
}

namespace {

// The points of the first wipe after each prime tower region, in G-code coordinates.
std::vector<Vec2d> wipes_after_tower(const std::string &gcode)
{
    const std::string &tower_start = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start);
    const std::string &tower_end   = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End);
    const std::string &wipe_start  = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    const std::string &wipe_end    = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_End);
    std::vector<Vec2d> points;
    for (size_t pos = gcode.find(tower_end); pos != std::string::npos; pos = gcode.find(tower_end, pos + 1)) {
        const size_t start = gcode.find(wipe_start, pos);
        if (start == std::string::npos)
            break;
        const size_t end = gcode.find(wipe_end, start);
        if (end == std::string::npos || gcode.find(tower_start, pos) < start)
            continue;
        GCodeReader reader;
        reader.parse_buffer(gcode.substr(start, end - start), [&points](GCodeReader &, const GCodeReader::GCodeLine &line) {
            if (line.has_x() && line.has_y())
                points.emplace_back(double(line.x()), double(line.y()));
        });
    }
    return points;
}

} // namespace

// Orca #17681: the wipe path kept after a toolchange was in the frame of the first plate, so on a later plate
// the first wipe after the tower ran towards the first plate.
TEST_CASE("The first wipe after the prime tower is the same on every plate", "[Wipe][WipeTower][Regression]")
{
    for (const char *tower_type : { "type1", "type2" }) {
        INFO("tower " << tower_type);
        DynamicPrintConfig config = cone_reservation_config("rectangle", "0");
        config.set_deserialize_strict({ { "wipe_tower_type", tower_type }, { "wipe", "1,1" }, { "wipe_distance", "2,2" } });
        auto tower_wipes = [&config](const Vec3d &plate_origin) {
            Print print;
            Model model;
            // The objects and the tower are placed relative to the plate, so the G-code is the same on every plate.
            load_cube_and_pillar(print, model, config, plate_origin, Vec3d(150., 100., 0.));
            return wipes_after_tower(Test::gcode(print));
        };
        const std::vector<Vec2d> first_plate = tower_wipes(Vec3d::Zero());
        const std::vector<Vec2d> other_plate = tower_wipes(Vec3d(300., 300., 0.));
        REQUIRE_FALSE(first_plate.empty());
        REQUIRE(other_plate.size() == first_plate.size());
        for (size_t i = 0; i < first_plate.size(); ++i) {
            INFO("wipe point " << i);
            CHECK(other_plate[i].x() == Approx(first_plate[i].x()).margin(0.01));
            CHECK(other_plate[i].y() == Approx(first_plate[i].y()).margin(0.01));
        }
    }
}

// Orca #17681: a Hilbert curve bottom surface skips the retraction of a travel on the first layer. That also
// skipped the part of the retraction left for after a wipe, so the wipe retracted only what it did on the way.
TEST_CASE("A wipe retracts the full length on a first layer with Hilbert curve bottom surfaces", "[Wipe][RetractionSplit][Regression]")
{
    DynamicPrintConfig config = wipe_config("classic", false);
    config.set_deserialize_strict({
        {"gcode_flavor", "marlin2"},
        {"use_relative_e_distances", "1"},
        {"bottom_surface_pattern", "hilbertcurve"},
        {"retraction_minimum_travel", "0"},
        {"retraction_length", "0.8"},
        {"retract_before_wipe", "0%"},
        {"retract_after_wipe", "50%"},
        {"retraction_speed", "25.5"},
        {"role_based_wipe_speed", "0"},
        {"wipe_speed", "100"},
        {"wipe_distance", "2"},
    });
    // Two cubes, so each layer travels between them and retracts with a wipe.
    const std::string output = slice({make_cube(10., 10., 1.), make_cube(10., 10., 1.)}, config);
    const std::string &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Start);
    bool   wipe_seen = false;
    double retracted = 0.;
    size_t wipes = 0;
    size_t first_layer_wipes = 0;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.comment().find(start_tag) == 0) {
            wipe_seen = true;
        } else if (line.retracting(self)) {
            retracted -= line.dist_E(self);
        } else if (line.extruding(self) && line.dist_XY(self) > EPSILON) {
            if (wipe_seen) {
                INFO("z " << self.z());
                // The 50% left for after the wipe counts too.
                CHECK(retracted == Approx(0.8).margin(0.0001));
                ++wipes;
                if (self.z() < 0.2 + EPSILON)
                    ++first_layer_wipes;
            }
            retracted = 0.;
            wipe_seen = false;
        }
    });
    REQUIRE(first_layer_wipes > 0);
    REQUIRE(wipes > first_layer_wipes);
}

// Orca #17681: the same skip also dropped the retraction of a toolchange.
TEST_CASE("A toolchange retracts on a first layer with Hilbert curve bottom surfaces", "[Wipe][Regression]")
{
    // Without a wipe or a prime tower, GCode::set_extruder() retracts for the toolchange.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000", "#0000FF"};
    config.set_deserialize_strict({
        {"nozzle_diameter", "0.4,0.4"},
        {"filament_diameter", "1.75,1.75"},
        {"single_extruder_multi_material", "0"},
        {"gcode_flavor", "marlin2"},
        {"use_relative_e_distances", "1"},
        {"bottom_surface_pattern", "hilbertcurve"},
        {"wipe", "0,0"},
        {"retraction_length", "0.8,0.8"},
        {"retract_length_toolchange", "5,5"},
        {"enable_prime_tower", "0"},
        {"skirt_loops", "0"},
        {"brim_type", "no_brim"},
        {"enable_support", "0"},
    });
    Print print;
    Model model;
    // The pillar prints with the second filament, so the first layer changes filaments.
    load_cube_and_pillar(print, model, config, Vec3d::Zero(), Vec3d(150., 100., 0.));
    const std::string gcode = Test::gcode(print);

    double retracted = 0.;
    bool   extruded  = false;
    bool   changed   = false;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view cmd = line.cmd();
        if (extruded && cmd.size() > 1 && cmd[0] == 'T' && cmd[1] >= '0' && cmd[1] <= '9') {
            changed = true;
            self.quit_parsing();
        } else if (line.retracting(self)) {
            retracted -= line.dist_E(self);
        } else if (line.extruding(self) && line.dist_XY(self) > EPSILON) {
            extruded  = true;
            retracted = 0.;
        }
    });
    REQUIRE(changed);
    REQUIRE(parser.z() < 0.3);
    CHECK(retracted == Approx(5.).margin(1e-4));
}
