#include <catch2/catch.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <clocale>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#ifndef _WIN32
#ifdef __APPLE__
#include <xlocale.h>
#else
#include <locale.h>
#endif
#endif

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

// Orca #15133: on Klipper the wipe tower's planner flush is M400 and its dwell is G4 P<ms>.
// Klipper's G4 reads only P (milliseconds), so "G4 S0" neither synchronized nor waited there.

// Taken from the config enum map rather than hand-listed, so a flavor added to GCodeFlavor later
// is covered here without editing this file.
static std::vector<GCodeFlavor> non_klipper_flavors()
{
    std::vector<GCodeFlavor> flavors;
    for (const auto &kv : ConfigOptionEnum<GCodeFlavor>::get_enum_values())
        if (GCodeFlavor(kv.second) != gcfKlipper)
            flavors.push_back(GCodeFlavor(kv.second));
    return flavors;
}

static std::string flavor_name(GCodeFlavor flavor)
{
    return ConfigOptionEnum<GCodeFlavor>::get_enum_names()[int(flavor)];
}

TEST_CASE("Klipper flushes the wipe tower planner queue with M400", "[WipeTower][KlipperFlush]")
{
    CHECK(std::string(flush_planner_queue_command(gcfKlipper)) == "M400\n");
}

TEST_CASE("Other flavors flush the wipe tower planner queue with a zero dwell", "[WipeTower][KlipperFlush]")
{
    const GCodeFlavor flavor = GENERATE(from_range(non_klipper_flavors()));
    INFO("gcode flavor: " << flavor_name(flavor));
    CHECK(std::string(flush_planner_queue_command(flavor)) == "G4 S0\n");
}

// 1.5 s is exactly representable as a float, so neither form can drift when rounded.
TEST_CASE("Klipper waits in the wipe tower with a millisecond dwell", "[WipeTower][KlipperFlush]")
{
    CHECK(wait_command(gcfKlipper, 1.5f) == "G4 P1500\n");
}

TEST_CASE("Other flavors wait in the wipe tower with a seconds dwell", "[WipeTower][KlipperFlush]")
{
    const GCodeFlavor flavor = GENERATE(from_range(non_klipper_flavors()));
    INFO("gcode flavor: " << flavor_name(flavor));
    CHECK(wait_command(flavor, 1.5f) == "G4 S1.500\n");
}

// Orca #15146: the prime tower is validated against the real printable outline, so the placement clamps
// have to agree with it wherever that outline is not a rectangle. A regular hexagon inscribed in a 200mm
// circle stands in for the shipped delta beds.
TEST_CASE("The wipe tower placement clamp follows a non-rectangular bed outline", "[WipeTower][TowerPlacement]")
{
    const coord_t margin = scaled<coord_t>(1.);
    auto square_at = [](double x, double y, double side) {
        return BoundingBox(Point::new_scale(x, y), Point::new_scale(x + side, y + side));
    };
    // Does the footprint, padded by pad, sit inside the outline once the returned move is applied?
    auto lands_inside = [](BoundingBox box, const Polygons &bed, const Vec2f &move, coord_t pad) {
        box.translate(Point::new_scale(move.x(), move.y()));
        return diff(Polygons{box.inflated(pad).polygon()}, bed).empty();
    };

    const Polygons hex_bed{make_circle_num_segments(scaled<double>(100.), 6)};
    const Polygons square_bed{Polygon::new_scale(Pointfs{{0., 0.}, {200., 0.}, {200., 200.}, {0., 200.}})};

    SECTION("a rectangular bed is left to the bounding box clamp") {
        CHECK(WipeTower::outline_fills_bounding_box(square_bed));
        CHECK_FALSE(WipeTower::outline_fills_bounding_box(hex_bed));
        const Vec2f move = WipeTower::move_box_inside_polygon(square_at(50., 50., 30.), square_bed, margin);
        CHECK_THAT(move.x(), Catch::Matchers::WithinAbs(0., 1e-6));
        CHECK_THAT(move.y(), Catch::Matchers::WithinAbs(0., 1e-6));
    }

    // Dragging the tower off one edge may not pull it away from the other, or it would jump out from
    // under the cursor instead of sliding along the edge.
    SECTION("only the violated axis is clamped") {
        const Vec2f move = WipeTower::move_box_inside_polygon(square_at(185., 50., 30.), square_bed, margin);
        CHECK_THAT(move.x(), Catch::Matchers::WithinAbs(-16., 1e-6));
        CHECK_THAT(move.y(), Catch::Matchers::WithinAbs(0., 1e-6));
    }

    SECTION("a footprint already inside the outline is left alone") {
        const Vec2f move = WipeTower::move_box_inside_polygon(square_at(-15., -15., 30.), hex_bed, margin);
        CHECK_THAT(move.x(), Catch::Matchers::WithinAbs(0., 1e-6));
        CHECK_THAT(move.y(), Catch::Matchers::WithinAbs(0., 1e-6));
    }

    SECTION("a footprint in the bounding box corner is pulled onto the bed") {
        const BoundingBox box = square_at(55., 50., 30.);
        REQUIRE_FALSE(lands_inside(box, hex_bed, Vec2f::Zero(), margin)); // in the bbox, off the hexagon
        CHECK(lands_inside(box, hex_bed, WipeTower::move_box_inside_polygon(box, hex_bed, margin), margin));
    }

    // An unresolved auto brim width reaches the drag clamp as a negative margin. Padding by it would
    // shrink the footprint and hand back a position the slice validation still rejects.
    SECTION("a negative margin still lands the footprint inside the outline") {
        const BoundingBox box  = square_at(55., 50., 30.);
        const coord_t     brim = scaled<coord_t>(-0.5);
        CHECK(lands_inside(box, hex_bed, WipeTower::move_box_inside_polygon(box, hex_bed, brim), 0));
    }

    SECTION("a footprint too large for the bed is left alone") {
        const Vec2f move = WipeTower::move_box_inside_polygon(square_at(-200., -200., 400.), hex_bed, margin);
        CHECK_THAT(move.x(), Catch::Matchers::WithinAbs(0., 1e-6));
        CHECK_THAT(move.y(), Catch::Matchers::WithinAbs(0., 1e-6));
    }

    // Edge: the FLSun S1 style bed, a 320 mm circle centred on the origin. A tower in its
    // bounding-box corner is pulled onto the disc.
    SECTION("a corner of a circular bed centred on the origin is pulled onto the disc") {
        const Polygons disc{make_circle_num_segments(scaled<double>(160.), 72)};
        const BoundingBox box = square_at(100., 100., 40.);
        REQUIRE_FALSE(lands_inside(box, disc, Vec2f::Zero(), margin));
        const Vec2f move = WipeTower::move_box_inside_polygon(box, disc, margin);
        CHECK(lands_inside(box, disc, move, margin));
        CHECK(move.x() < 0.f);
        CHECK(move.y() < 0.f);
    }
}

// Orca #15146: on a non-rectangular bed the plate's bounding box has corners the bed does not. A tower
// placed in one is reported before slicing by the last check of Print::validate(), from the body estimate
// alone; one on the bed passes. Checked directly and through validate().
static std::string validate_tower_on_round_bed(double tower_x, double tower_y, bool through_validate)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value    = 2;
    config.option<ConfigOptionInt>("wall_filament")->value          = 1;
    config.option<ConfigOptionInt>("sparse_infill_filament")->value = 1;
    config.option<ConfigOptionInt>("solid_infill_filament")->value  = 1;
    config.option<ConfigOptionFloat>("prime_tower_width")->value    = 35.;
    // Relative E needs a G92 E0 per layer or validate() stops on that first.
    config.option<ConfigOptionString>("layer_change_gcode")->value  = "G92 E0";
    config.option<ConfigOptionFloats>("wipe_tower_x")->values       = {tower_x};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values       = {tower_y};
    // A 200 mm disc centred on the origin, as the delta profiles define their beds; the test cube is
    // arranged around the origin too.
    Pointfs disc;
    for (int i = 0; i < 72; ++i) {
        const double a = 2. * PI * double(i) / 72.;
        disc.emplace_back(100. * std::cos(a), 100. * std::sin(a));
    }
    config.option<ConfigOptionPoints>("printable_area")->values = disc;

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    // Re-applied as the GUI does on every change, so the tower is planned with the objects known.
    print.apply(model, config);
    REQUIRE(print.has_wipe_tower());
    return through_validate ? print.validate().string : print.prime_tower_off_bed_error();
}

TEST_CASE("A prime tower in a corner a round bed does not have fails validation", "[WipeTower][TowerPlacement]")
{
    // Body from (60, 60): its far corner is about 134 mm from the centre of a 100 mm radius bed.
    const bool through_validate = GENERATE(false, true);
    INFO("through validate(): " << through_validate);
    CHECK_THAT(validate_tower_on_round_bed(60., 60., through_validate), Catch::Matchers::Contains("partially outside the printable area"));
    // Body from (-55, -60), clear of the cube at the centre and well inside the disc.
    CHECK_THAT(validate_tower_on_round_bed(-55., -60., through_validate), !Catch::Matchers::Contains("partially outside the printable area"));
}

// The G-code inside each WIPE_TOWER_START / WIPE_TOWER_END pair, concatenated, so an M400 emitted
// outside the tower (start / end G-code, the pre-heat injector) cannot create a false match.
static std::string wipe_tower_regions(const std::string &gcode)
{
    const std::string &start_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start);
    const std::string &end_tag   = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End);
    std::string regions;
    size_t      pos = 0;
    while (true) {
        const size_t start = gcode.find(start_tag, pos);
        if (start == std::string::npos)
            break;
        const size_t end = gcode.find(end_tag, start);
        if (end == std::string::npos)
            break;
        regions.append(gcode, start, end - start);
        pos = end + 1;
    }
    return regions;
}

// A two-filament print: outer wall in filament 2, the rest in filament 1, so every layer
// runs the toolchange path and its flush_planner_queue(). Same shape as test_print.cpp's
// "prepare and slice agree on the plate filaments" case (one apply keeps the tower).
static DynamicPrintConfig two_filament_tower_config(const std::string &gcode_flavor, bool snapmaker_u1)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value    = 2;
    config.option<ConfigOptionInt>("wall_filament")->value          = 1;
    config.option<ConfigOptionInt>("sparse_infill_filament")->value = 1;
    config.option<ConfigOptionInt>("solid_infill_filament")->value  = 1;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values       = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values       = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value    = 35.;
    config.set_deserialize_strict({ { "gcode_flavor", gcode_flavor } });
    if (snapmaker_u1)
        config.set_key_value("printer_model", new ConfigOptionString("Snapmaker U1"));
    return config;
}

static std::string slice_two_filament_tower(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.has_wipe_tower());
    return Test::gcode(print);
}

static std::string slice_two_filament_tower(const std::string &gcode_flavor, bool snapmaker_u1)
{
    return slice_two_filament_tower(two_filament_tower_config(gcode_flavor, snapmaker_u1));
}

// change_filament_gcode for the Klipper sections: a marker comment, so no slicer output changes.
static const char *const toolchange_mark = "; TOOLCHANGE_MARK\n";

// On Klipper the tower syncs motion only right before a temperature command and, with
// `sync_before_change`, once per toolchange at the end of the unload, so change_filament_gcode
// can't run while the unload is still queued. Any other M400 just stalls the toolhead.
static bool m400_only_where_needed(const std::string &gcode, bool sync_before_change)
{
    bool synced = false; // a bare M400 since the last change_filament_gcode
    std::istringstream lines(gcode);
    for (std::string line, prev; std::getline(lines, line); prev = line) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (prev == "M400" && line.rfind("M104", 0) != 0 && line.rfind("M109", 0) != 0) {
            if (!sync_before_change || synced)
                return false;
            synced = true;
        }
        if (line.find("; TOOLCHANGE_MARK") != std::string::npos) {
            if (sync_before_change && !synced)
                return false;
            synced = false;
        }
    }
    return true;
}

TEST_CASE("The wipe tower's toolchange planner flush follows the gcode flavor", "[WipeTower][KlipperFlush]")
{
    SECTION("klipper") {
        const std::string tower_type = GENERATE(as<std::string>{}, "type1", "type2");
        CAPTURE(tower_type);
        DynamicPrintConfig config = two_filament_tower_config("klipper", false);
        config.set_deserialize_strict({ { "wipe_tower_type", tower_type }, { "change_filament_gcode", toolchange_mark } });
        const std::string tower = wipe_tower_regions(slice_two_filament_tower(config));
        REQUIRE_FALSE(tower.empty());
        CHECK_THAT(tower, !Catch::Matchers::Contains("G4 S0"));
        // Only type2 syncs at the end of the unload; type1's toolchange_Unload is compiled out.
        CHECK(m400_only_where_needed(tower, tower_type == std::string("type2")));
    }
    SECTION("marlin") {
        const std::string tower = wipe_tower_regions(slice_two_filament_tower("marlin", false));
        REQUIRE_FALSE(tower.empty());
        CHECK_THAT(tower, Catch::Matchers::Contains("G4 S0"));
        CHECK_THAT(tower, !Catch::Matchers::Contains("M400"));
    }
    SECTION("klipper, single extruder multi material") {
        // The SEMM path changes the temperature inside the tower; the sync before M104 must stay.
        DynamicPrintConfig config = two_filament_tower_config("klipper", false);
        config.set_deserialize_strict({
            { "single_extruder_multi_material", "1" },
            { "change_filament_gcode",          toolchange_mark },
            { "nozzle_temperature",             "200,220" },
            { "nozzle_temperature_initial_layer", "200,220" },
        });
        const std::string tower = wipe_tower_regions(slice_two_filament_tower(config));
        REQUIRE_FALSE(tower.empty());
        CHECK_THAT(tower, Catch::Matchers::Contains("M400\nM104"));
        CHECK(m400_only_where_needed(tower, true));
    }
}

// EDGE: the U1 is a Klipper printer whose tower takes Edge's U1-only writer paths (is_snapmaker_u1:
// M220 B/R, SET_PRESSURE_ADVANCE, stagger). Its flush must be M400 too, and no seconds dwell may remain.
TEST_CASE("The Snapmaker U1 tower flushes with M400 and never a seconds dwell", "[WipeTower][KlipperFlush]")
{
    const std::string tower = wipe_tower_regions(slice_two_filament_tower("klipper", true));
    REQUIRE_FALSE(tower.empty());
    CHECK_THAT(tower, Catch::Matchers::Contains("CP TOOLCHANGE"));
    CHECK_THAT(tower, Catch::Matchers::Contains("M400"));
    CHECK_THAT(tower, !Catch::Matchers::Contains("G4 S"));
}

// OrcaSlicer #17662: Type 2 (WipeTower2) emitted no acceleration of its own, so on Klipper the
// tower printed at the travel acceleration left by the move onto it. Edge already sets print
// acceleration on the Type 1 ramming path; this checks the Type 2 path does the same.
TEST_CASE("A Type 2 tower extrudes at the default or first layer acceleration", "[WipeTower]")
{
    // Every acceleration a tower move could inherit differs from the two it should print at: the
    // travel to the tower (one ACCEL on Klipper) and the walls printed right before the toolchange
    // (Marlin 2 keeps the print acceleration apart from the travel one). The machine limits sit
    // above all of them, since Klipper also caps ACCEL at the X and Y limits.
    const std::string flavor      = GENERATE(as<std::string>{}, "klipper", "marlin2");
    // A toolchanger that doesn't ram changes tools in place, then travels into the tower through
    // the opening the skip points leave in its wall (Edge: wipe_tower_wall_gap).
    const bool        toolchanger = GENERATE(false, true);
    DynamicPrintConfig config = two_filament_tower_config(flavor, false);
    if (toolchanger) {
        config.set_deserialize_strict({
            { "single_extruder_multi_material", "0" },
            { "wipe_tower_wall_gap",            "1" },
            { "filament_multitool_ramming",     "0,0" },
        });
    }
    config.set_deserialize_strict({ { "wipe_tower_type", "type2" },
                                    { "default_acceleration", "3000" }, { "initial_layer_acceleration", "500" },
                                    { "travel_acceleration", "8000" }, { "initial_layer_travel_acceleration", "6000" },
                                    { "outer_wall_acceleration", "2000" }, { "inner_wall_acceleration", "2000" },
                                    { "machine_max_acceleration_extruding", "20000,20000" },
                                    { "machine_max_acceleration_x", "20000,20000" }, { "machine_max_acceleration_y", "20000,20000" },
                                    { "machine_max_acceleration_travel", "20000,20000" } });
    const std::string gcode = slice_two_filament_tower(config);

    const std::string &layer_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    // By role rather than the toolchange tags, so the passes that only finish a tower layer count too.
    const std::string  role_tag  = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    const std::string  tower_tag = role_tag + ExtrusionEntity::role_to_string(erWipeTower);
    std::set<unsigned int> first_layer, other_layers;
    unsigned int acceleration = 0;
    size_t       layers       = 0;
    bool         in_tower     = false;
    GCodeReader  parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string &raw = line.raw();
        const std::string  klipper_accel = " ACCEL=";
        const size_t       klipper_at    = raw.find(klipper_accel);
        float value = 0.f;
        if (raw == ";" + layer_tag)
            ++layers;
        else if (raw.rfind(role_tag, 0) == 0)
            in_tower = raw == tower_tag;
        else if (line.cmd_is("M204") && (line.has_value('P', value) || line.has_value('S', value)))
            acceleration = (unsigned int) value;
        else if (line.cmd_is("SET_VELOCITY_LIMIT") && klipper_at != std::string::npos)
            acceleration = (unsigned int) std::stoul(raw.substr(klipper_at + klipper_accel.size()));
        else if (in_tower && line.extruding(self) && line.dist_XY(self) > 0.f)
            (layers == 1 ? first_layer : other_layers).insert(acceleration);
    });

    CAPTURE(flavor, toolchanger);
    CHECK(first_layer == std::set<unsigned int>{ 500 });
    CHECK(other_layers == std::set<unsigned int>{ 3000 });
}

// ---------------------------------------------------------------------------------------------------
// Orca #15144: wait for the toolchange temperature on the wipe tower (wait_for_temp_on_wipe_tower).
// Ported from upstream's test_multifilament.cpp cases onto this file's two-filament WipeTower2 slice
// (Edge has no slice_with_object_overrides / multifilament_config harness): one cube, outer wall in
// filament 2 and the rest in filament 1, so every layer has a tool change on the tower.

static const char *const WAIT_TAG = "_WAIT_FOR_TEMP_ON_WIPE_TOWER";

static DynamicPrintConfig wait_for_temp_config(bool wait_on_tower)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = true;
    config.option<ConfigOptionBool>("enable_support")->value       = false;
    config.option<ConfigOptionBool>("spiral_mode")->value          = false;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("purge_in_prime_tower")->value           = false;
    config.option<ConfigOptionInt>("outer_wall_filament")->value    = 2;
    config.option<ConfigOptionInt>("wall_filament")->value          = 1;
    config.option<ConfigOptionInt>("sparse_infill_filament")->value = 1;
    config.option<ConfigOptionInt>("solid_infill_filament")->value  = 1;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values       = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values       = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value    = 35.;
    config.set_deserialize_strict({
        // set_extruder's standby / restore pair (OozePrevention), which the option demotes and moves.
        { "ooze_prevention", "1" },
        { "standby_temperature_delta", "-40" },
        // The post-processor's own preheat pass also inserts an M104 for the incoming filament ahead
        // of the Tn; switch it off so the temperature commands under test are the only ones.
        { "preheat_time", "0" },
        { "wait_for_temp_on_wipe_tower", wait_on_tower ? "1" : "0" },
    });
    return config;
}

static std::string slice_wait_for_temp(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.has_wipe_tower());
    return Test::gcode(print);
}

static std::vector<std::string> split_lines(const std::string &gcode)
{
    std::vector<std::string> lines;
    std::istringstream       stream(gcode);
    for (std::string line; std::getline(stream, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.emplace_back(std::move(line));
    }
    return lines;
}

static bool is_tool_line(const std::string &l) { return l.size() >= 2 && l[0] == 'T' && std::isdigit((unsigned char) l[1]); }
static bool is_tagged_wait(const std::string &l) { return l.find(WAIT_TAG) != std::string::npos; }
// Temperature of an M104/M109, or -1 when the line is neither.
static int temp_of(const std::string &l)
{
    if (l.rfind("M104", 0) != 0 && l.rfind("M109", 0) != 0)
        return -1;
    const size_t s = l.find(" S");
    return s == std::string::npos ? -1 : std::stoi(l.substr(s + 2));
}

// X where the nozzle sits while each tagged wait blocks: the nearest preceding G1 carrying an X
// (the park travel emitted just before the wait).
static std::vector<double> wait_park_xs(const std::string &gcode)
{
    const std::vector<std::string> lines = split_lines(gcode);
    std::vector<double>            xs;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].rfind("M109", 0) != 0 || !is_tagged_wait(lines[i]))
            continue;
        for (size_t j = i; j-- > 0;) {
            if (lines[j].rfind("G1 ", 0) != 0)
                continue;
            const size_t x_pos = lines[j].find('X');
            if (x_pos == std::string::npos)
                continue;
            xs.push_back(std::stod(lines[j].substr(x_pos + 1)));
            break;
        }
    }
    return xs;
}

// Upstream: "Toolchange temperature wait moves to the wipe tower when enabled". With the option the
// blocking M109 moves from right after the Tn to a stop beside the tower, tagged, after the tool change
// and before the first extrusion of the purge; the restore that used to block there becomes a
// non-blocking M104 ahead of the Tn, so the incoming tool heats up over the change itself.
TEST_CASE("Toolchange temperature wait moves to the wipe tower when enabled", "[WipeTower][WaitForTemp]")
{
    const bool wait_on_tower = GENERATE(false, true);
    DYNAMIC_SECTION("wait_for_temp_on_wipe_tower " << (wait_on_tower ? 1 : 0)) {
        const std::string              gcode = slice_wait_for_temp(wait_for_temp_config(wait_on_tower));
        const std::vector<std::string> lines = split_lines(gcode);

        const auto is_m109_line     = [](const std::string &l) { return l.rfind("M109", 0) == 0; };
        // A non-blocking set-temperature naming one specific tool, e.g. "M104 S255 T1".
        const auto is_m104_for_tool = [](const std::string &l, int tool) {
            if (l.rfind("M104", 0) != 0)
                return false;
            const std::string token = " T" + std::to_string(tool);
            const size_t      at    = l.find(token);
            return at != std::string::npos && (at + token.size() >= l.size() || !std::isdigit((unsigned char) l[at + token.size()]));
        };
        const auto is_extruding = [](const std::string &l) {
            if (l.rfind("G1 ", 0) != 0)
                return false;
            const size_t e = l.find(" E");
            return e != std::string::npos && l.find_first_of("XY") != std::string::npos && e + 2 < l.size() && l[e + 2] != '-';
        };

        int checked_blocks = 0;
        for (size_t i = 0; i < lines.size(); ++i) {
            if (lines[i].find("; CP TOOLCHANGE START") == std::string::npos)
                continue;
            size_t block_end = i;
            while (block_end < lines.size() && lines[block_end].find("; CP TOOLCHANGE END") == std::string::npos)
                ++block_end;
            size_t tool_line = block_end;
            for (size_t j = i; j < block_end; ++j)
                if (is_tool_line(lines[j])) {
                    tool_line = j;
                    break;
                }
            if (tool_line == block_end) {
                i = block_end;
                continue; // a block without a tool change
            }
            ++checked_blocks;

            // Where the incoming tool's target temperature is raised, relative to its Tn.
            const int new_tool = std::stoi(lines[tool_line].substr(1));
            size_t    preheat = tool_line, restore = block_end;
            for (size_t j = i; j < tool_line; ++j)
                if (is_m104_for_tool(lines[j], new_tool)) {
                    preheat = j;
                    break;
                }
            for (size_t j = tool_line + 1; j < block_end; ++j)
                if (is_m104_for_tool(lines[j], new_tool)) {
                    restore = j;
                    break;
                }

            size_t tagged_wait = block_end, untagged_m109 = block_end, first_extrusion = block_end;
            for (size_t j = tool_line + 1; j < block_end; ++j) {
                if (is_m109_line(lines[j]) && tagged_wait == block_end && is_tagged_wait(lines[j]))
                    tagged_wait = j;
                if (is_m109_line(lines[j]) && untagged_m109 == block_end && !is_tagged_wait(lines[j]))
                    untagged_m109 = j;
                if (first_extrusion == block_end && is_extruding(lines[j]))
                    first_extrusion = j;
            }
            INFO("toolchange block at line " << i + 1);
            if (wait_on_tower) {
                // The only blocking wait is the tagged one, parked beside the tower before the purge.
                REQUIRE(tagged_wait < block_end);
                CHECK(untagged_m109 == block_end);
                // The target is raised ahead of the tool change and nothing sets it again afterwards.
                CHECK(preheat < tool_line);
                CHECK(restore == block_end);
                REQUIRE(first_extrusion < block_end);
                CHECK(tagged_wait < first_extrusion);
                // The pre-heat names the temperature the tower waits on.
                CHECK(temp_of(lines[preheat]) == temp_of(lines[tagged_wait]));
                // The travel preceding the wait parks outside the purge area of this block.
                size_t stop_line = block_end;
                for (size_t j = tagged_wait; j-- > tool_line;)
                    if (lines[j].rfind("G1 ", 0) == 0 && lines[j].find('X') != std::string::npos) {
                        stop_line = j;
                        break;
                    }
                REQUIRE(stop_line < block_end);
                const double stop_x = std::stod(lines[stop_line].substr(lines[stop_line].find('X') + 1));
                double purge_min_x = std::numeric_limits<double>::max(), purge_max_x = std::numeric_limits<double>::lowest();
                for (size_t j = tagged_wait; j < block_end; ++j) {
                    const size_t x_pos = lines[j].find('X');
                    if (!is_extruding(lines[j]) || x_pos == std::string::npos)
                        continue;
                    const double x = std::stod(lines[j].substr(x_pos + 1));
                    purge_min_x    = std::min(purge_min_x, x);
                    purge_max_x    = std::max(purge_max_x, x);
                }
                REQUIRE(purge_min_x <= purge_max_x);
                INFO("stop travel: " << lines[stop_line] << " purge x range: " << purge_min_x << ".." << purge_max_x);
                const bool beside_tower = stop_x < purge_min_x - 0.5 || stop_x > purge_max_x + 0.5;
                CHECK(beside_tower);
            } else {
                // Stock behaviour: the blocking wait follows the tool change command directly, and
                // nothing raises the incoming tool's target before it.
                REQUIRE(untagged_m109 < block_end);
                CHECK(tagged_wait == block_end);
                CHECK(preheat == tool_line);
                if (first_extrusion < block_end)
                    CHECK(untagged_m109 < first_extrusion);
            }
            i = block_end;
        }
        REQUIRE(checked_blocks > 0);
        if (!wait_on_tower)
            CHECK(gcode.find(WAIT_TAG) == std::string::npos);
    }
}

// Upstream: "Wipe tower priming pre-heats to the first layer temperature". Priming runs before the first
// layer is set up, so set_extruder sees no layer: on_first_layer() is false and print_z is the initial
// layer height rather than 0. The tower blocks on the first layer temperature there, so the pre-heat
// raised ahead of each priming Tn has to name that same temperature.
TEST_CASE("Wipe tower priming pre-heats to the first layer temperature", "[WipeTower][WaitForTemp]")
{
    DynamicPrintConfig config = wait_for_temp_config(true);
    config.set_deserialize_strict({
        { "single_extruder_multi_material_priming", "1" },
        // Distinct enough that picking the wrong one is unambiguous.
        { "nozzle_temperature_initial_layer", "215,215" },
        { "nozzle_temperature", "240,240" },
    });
    const std::vector<std::string> lines = split_lines(slice_wait_for_temp(config));

    size_t start = lines.size(), end = lines.size();
    for (size_t i = 0; i < lines.size(); ++i) {
        if (start == lines.size() && lines[i].find("; CP PRIMING START") != std::string::npos)
            start = i;
        else if (start < lines.size() && lines[i].find("; CP PRIMING END") != std::string::npos) {
            end = i;
            break;
        }
    }
    REQUIRE(start < end);

    int checked_waits = 0;
    for (size_t i = start; i < end; ++i) {
        if (!is_tagged_wait(lines[i]))
            continue;
        ++checked_waits;
        INFO("priming wait at line " << i + 1 << ": " << lines[i]);
        CHECK(temp_of(lines[i]) == 215); // the tower waits on the first layer temperature
        // The most recent set-temperature before it is the pre-heat, and must agree with it.
        int preheat = -1;
        for (size_t j = i; j-- > start;)
            if ((preheat = temp_of(lines[j])) != -1)
                break;
        CHECK(preheat == 215);
    }
    REQUIRE(checked_waits > 0); // the feature under test is active
}

// Upstream: "Wipe tower temperature-wait park is regenerated when the tower moves". The park picks its
// side of the tower from the tower position at psWipeTower time, while the export shifts the cached
// moves by the current position. Moving the tower normally invalidates only psSkirtBrim, but the park
// makes the tower G-code bed-relative, so a GUI-style move and re-slice on the same Print must
// regenerate the tower. Contract: every tagged wait parks inside the printable area.
TEST_CASE("Wipe tower temperature-wait park is regenerated when the tower moves", "[WipeTower][WaitForTemp]")
{
    // Rectangle wall and no brim keep the tower-local footprint inside [0, 35], so the park sits at the
    // generator's 2 mm side gap. A 200 mm bed centred on the origin, where the test cube is arranged.
    DynamicPrintConfig config = wait_for_temp_config(true);
    config.set_deserialize_strict({
        { "wipe_tower_wall_type", "rectangle" },
        { "prime_tower_brim_width", "0" },
        { "printable_area", "-100x-100,100x-100,100x100,-100x100" },
        { "wipe_tower_x", "-100" },
        { "wipe_tower_y", "30" },
    });
    config.set_key_value("gcode_comments", new ConfigOptionBool(true));

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.has_wipe_tower());

    const std::vector<double> at_edge_parks = wait_park_xs(Test::gcode(print));
    REQUIRE(!at_edge_parks.empty()); // the feature under test is active
    for (double x : at_edge_parks) {
        INFO("wait park X " << x << " with the tower at x=-100 on a -100..100 bed");
        CHECK(x >= -100.05);
        CHECK(x <= 100.05);
    }
    REQUIRE(print.is_step_done(psWipeTower));

    // Move the tower to the right bed edge (64 + 35 = 99 keeps the body printable) and re-apply on the
    // SAME Print, assembled the way init_print assembled the first config so wipe_tower_x is the only
    // difference. The cached right-side park would export at 64 + 37 = 101, off the bed; regeneration
    // pulls it back against the bed edge.
    config.set_deserialize_strict({ { "wipe_tower_x", "64" } });
    DynamicPrintConfig moved_config = DynamicPrintConfig::full_print_config();
    moved_config.apply(config);
    print.apply(model, moved_config);
    CHECK_FALSE(print.is_step_done(psWipeTower)); // the move must regenerate the tower

    const std::vector<double> moved_parks = wait_park_xs(Test::gcode(print));
    REQUIRE(!moved_parks.empty()); // the waits must survive the re-slice
    for (double x : moved_parks) {
        INFO("wait park X " << x << " with the tower at x=64 on a -100..100 bed");
        CHECK(x >= -100.05);
        CHECK(x <= 100.05);
    }
}

// EDGE: the tower interface (#119) heats a filament to its interface temperature in interface_before_wipe.
// With the option the tool change already waited for that temperature beside the tower, so the tower
// waits once, tagged, at the interface temperature, and interface_before_wipe adds no second M109.
TEST_CASE("Wipe tower temperature wait covers the tower interface temperature", "[WipeTower][WaitForTemp]")
{
    const bool wait_on_tower = GENERATE(false, true);
    DynamicPrintConfig config = wait_for_temp_config(wait_on_tower);
    config.set_deserialize_strict({
        { "wipe_tower_interface_temp", "1" },
        { "wipe_tower_interface_trigger", "every_toolchange" },
        { "filament_tower_interface_print_temp", "250,250" },
        { "nozzle_temperature_initial_layer", "220,220" },
        { "nozzle_temperature", "220,220" },
    });
    const std::vector<std::string> lines = split_lines(slice_wait_for_temp(config));

    int interface_blocks = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("; CP TOOLCHANGE START") == std::string::npos)
            continue;
        size_t block_end = i;
        while (block_end < lines.size() && lines[block_end].find("; CP TOOLCHANGE END") == std::string::npos)
            ++block_end;
        bool interface = false;
        int  waits_at_250 = 0, tagged_waits = 0;
        for (size_t j = i; j < block_end; ++j) {
            interface |= lines[j].find("; tower interface") != std::string::npos;
            if (lines[j].rfind("M109", 0) == 0 && temp_of(lines[j]) == 250)
                ++waits_at_250;
            if (lines[j].rfind("M109", 0) == 0 && is_tagged_wait(lines[j]))
                ++tagged_waits;
        }
        if (interface) {
            ++interface_blocks;
            INFO("interface toolchange block at line " << i + 1 << ", wait_for_temp_on_wipe_tower " << wait_on_tower);
            CHECK(waits_at_250 == 1);
            CHECK(tagged_waits == (wait_on_tower ? 1 : 0));
        }
        i = block_end;
    }
    REQUIRE(interface_blocks > 0);
}

// EDGE: the tower writes its wait for the G-code flavor, like the interface temperatures: RepRapFirmware
// sets the temperature with G10 and waits with M116 (upstream always writes M109).
TEST_CASE("Wipe tower temperature wait follows the gcode flavor", "[WipeTower][WaitForTemp]")
{
    DynamicPrintConfig config = wait_for_temp_config(true);
    config.set_deserialize_strict({ { "gcode_flavor", "reprapfirmware" } });
    const std::vector<std::string> lines = split_lines(slice_wait_for_temp(config));
    int tagged = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!is_tagged_wait(lines[i]))
            continue;
        ++tagged;
        INFO("line " << i + 1 << ": " << lines[i]);
        CHECK(lines[i].rfind("G10 S", 0) == 0);
        REQUIRE(i + 1 < lines.size());
        CHECK(lines[i + 1].rfind("M116", 0) == 0);
    }
    REQUIRE(tagged > 0);
}

// The option is off for single extruder multi-material whatever the profile says: SEMM runs its own
// unload / load temperature sequence on the tower.
TEST_CASE("Wipe tower temperature wait is off for single extruder multi-material", "[WipeTower][WaitForTemp]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    PrintConfig        print_config;
    print_config.apply(config, true);
    print_config.wait_for_temp_on_wipe_tower.value = true;
    print_config.single_extruder_multi_material.value = false;
    CHECK(WipeTower2::wait_for_temp_enabled(print_config));
    print_config.single_extruder_multi_material.value = true;
    CHECK_FALSE(WipeTower2::wait_for_temp_enabled(print_config));
    print_config.wait_for_temp_on_wipe_tower.value    = false;
    print_config.single_extruder_multi_material.value = false;
    CHECK_FALSE(WipeTower2::wait_for_temp_enabled(print_config));
}

// Orca #15035 + #15144 (8-3 review): the rib offset shifts the whole rib tower, so the heat-up park
// beside it has to be shifted the same way, or the park on the far side lands on the ribs. The park
// envelope is measured on generate_rib_polygon() and mapped through the writer, which adds the offset;
// this checks the result against the extrusions the tower actually prints on the same layer.
TEST_CASE("The temperature-wait park clears the shifted rib tower", "[WipeTower][WaitForTemp][RibOffset]")
{
    // Tower in the middle of the default 200 mm bed, so both sides are free and the near side is taken.
    const char *tower_x = GENERATE("15", "80", "150");
    CAPTURE(tower_x);
    DynamicPrintConfig config = wait_for_temp_config(true);
    config.set_deserialize_strict({
        { "wipe_tower_wall_type", "rib" },
        { "wipe_tower_rib_width", "8" },
        { "wipe_tower_fillet_wall", "1" },
        { "prime_tower_brim_width", "0" },
        { "wipe_tower_x", tower_x },
        { "wipe_tower_y", "120" },
    });
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.has_wipe_tower());
    Test::gcode(print);

    const auto &layers = print.wipe_tower_data().tool_changes;
    REQUIRE(!layers.empty());
    int checked_parks = 0;
    for (size_t layer_idx = 0; layer_idx < layers.size(); ++layer_idx) {
        // The tower's printed envelope on this layer, tower-local like the tcr G-code.
        BoundingBoxf envelope;
        for (const WipeTower::ToolChangeResult &tcr : layers[layer_idx])
            for (const WipeTower::Extrusion &e : tcr.extrusions)
                if (e.width > 0.f)
                    envelope.merge(e.pos.cast<double>());
        if (!envelope.defined)
            continue;
        if (layer_idx == 0) {
            // The ribs start at the tower position: the wall's first-layer box begins at 0/0.
            CHECK_THAT(envelope.min.x(), Catch::Matchers::WithinAbs(0., 0.05));
            CHECK_THAT(envelope.min.y(), Catch::Matchers::WithinAbs(0., 0.05));
        }
        for (const WipeTower::ToolChangeResult &tcr : layers[layer_idx]) {
            const std::vector<std::string> lines = split_lines(tcr.gcode);
            for (size_t i = 0; i < lines.size(); ++i) {
                if (lines[i].rfind("M109", 0) != 0 || !is_tagged_wait(lines[i]))
                    continue;
                // The park travel is the never-skip G1 right before the wait.
                size_t park = i;
                while (park > 0 && lines[park - 1].find(WipeTower2::never_skip_tag()) == std::string::npos)
                    --park;
                REQUIRE(park > 0);
                const std::string &move = lines[park - 1];
                REQUIRE(move.find('X') != std::string::npos);
                const double park_x = std::stod(move.substr(move.find('X') + 1));
                INFO("layer " << layer_idx << " park " << move << " envelope x " << envelope.min.x() << ".." << envelope.max.x());
                CHECK((park_x < envelope.min.x() - 0.4 || park_x > envelope.max.x() + 0.4));
                ++checked_parks;
            }
        }
    }
    REQUIRE(checked_parks > 0); // the feature under test is active
}

// Orca #15035 (9292db2f9f, 36bd453ac8): on a multi-tool printer that does not ram (the U1), every purge
// block is planned as whole wipe rows that continue the previous block's row lattice, and the wipe fills
// its box. Before, the planner reserved one wipe line too few (it counted on a ramming row that is never
// printed) and the wipe started a pitch inside the box, so adjacent blocks were two row pitches apart
// (a blank band in the tower) and the last block of a layer was cut short at the box edge.
static std::vector<double> wipe_rows_of(const std::string &tcr_gcode)
{
    std::vector<double> ys;
    bool   in_wipe = false;
    double x = 0., y = 0.;
    for (const std::string &line : split_lines(tcr_gcode)) {
        if (line.find("; CP TOOLCHANGE WIPE") != std::string::npos) { in_wipe = true; continue; }
        if (line.find("; CP TOOLCHANGE END") != std::string::npos) { in_wipe = false; continue; }
        if (line.rfind("G1 ", 0) != 0)
            continue;
        double nx = x, ny = y;
        bool   extrudes = false;
        std::istringstream words(line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3));
        for (std::string w; words >> w;) {
            if (w.size() < 2) continue;
            const double v = std::atof(w.c_str() + 1);
            if (w[0] == 'X') nx = v;
            else if (w[0] == 'Y') ny = v;
            else if (w[0] == 'E' && v > 0.) extrudes = true;
        }
        if (in_wipe && extrudes && std::abs(ny - y) < 1e-6 && std::abs(nx - x) > 1e-6)
            ys.push_back(std::round(ny * 1000.) / 1000.);
        x = nx;
        y = ny;
    }
    std::sort(ys.begin(), ys.end());
    ys.erase(std::unique(ys.begin(), ys.end()), ys.end());
    return ys;
}

TEST_CASE("Purge blocks of a non-ramming toolchanger tile the tower without blank bands", "[WipeTower][WholeRowWipe]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(3);
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF"};
    config.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "enable_support", "0" },
        { "single_extruder_multi_material", "0" },
        { "purge_in_prime_tower", "0" },
        { "filament_multitool_ramming", "0,0,0" },
        { "wipe_tower_wall_type", "rectangle" },
        { "wipe_tower_stagger_toolchange_start", "0" },
        { "prime_tower_width", "35" },
        { "prime_tower_brim_width", "0" },
        { "wipe_tower_x", "15" },
        { "wipe_tower_y", "120" },
        { "wall_filament", "1" },
        { "outer_wall_filament", "2" },
        { "sparse_infill_filament", "3" },
        { "solid_infill_filament", "3" },
        // Skins on the infill filament, as before the surface filaments followed the walls.
        {"top_surface_filament", "3"},
        {"bottom_surface_filament", "3"},
        { "gcode_comments", "1" },
    });
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(print.has_wipe_tower());
    Test::gcode(print);

    int checked_joints = 0;
    for (const std::vector<WipeTower::ToolChangeResult> &layer : print.wipe_tower_data().tool_changes) {
        std::vector<std::vector<double>> blocks;
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (std::vector<double> rows = wipe_rows_of(tcr.gcode); rows.size() >= 2)
                blocks.emplace_back(std::move(rows));
        if (blocks.size() < 2)
            continue;
        const double dy = blocks.front()[1] - blocks.front()[0];
        REQUIRE(dy > 0.1);
        std::sort(blocks.begin(), blocks.end(), [](const auto &a, const auto &b) { return a.front() < b.front(); });
        for (size_t i = 0; i < blocks.size(); ++i) {
            for (size_t k = 1; k < blocks[i].size(); ++k)
                CHECK(blocks[i][k] - blocks[i][k - 1] == Approx(dy).margin(0.011));
            if (i + 1 < blocks.size()) {
                INFO("block " << i << " ends at " << blocks[i].back() << ", the next starts at " << blocks[i + 1].front() << ", pitch " << dy);
                CHECK(blocks[i + 1].front() - blocks[i].back() == Approx(dy).margin(0.011));
                ++checked_joints;
            }
        }
    }
    REQUIRE(checked_joints > 0);
}

// Orca #15035 (56810c8c7f, 5b475e5e98): with wall gaps (skip points) on, the travel to a toolchange's
// tower entry goes around the tower and enters through the wall opening instead of crossing the printed
// tower. On a toolchanger without ramming (the U1) the tool changes in place and the entry travel is
// appended to the change_filament_gcode substitution. The tower turns 180 degrees every layer, so every
// other layer's entry is on the far side of the tower from the part: a direct hop there crosses it.
TEST_CASE("The tower entry travel goes around the tower when wall gaps are on", "[WipeTower][SkipPoints]")
{
    const bool gaps  = GENERATE(false, true);
    // #700: a rotated tower's entry walls are not vertical; the routed hop still has to cross the wall.
    const int  angle = GENERATE(0, 90);
    DYNAMIC_SECTION("wipe_tower_wall_gap " << gaps << " rotation " << angle) {
        DynamicPrintConfig config = wait_for_temp_config(false);
        config.set_deserialize_strict({
            { "wipe_tower_wall_type", "rectangle" },
            { "wipe_tower_wall_gap", gaps ? "1" : "0" },
            { "wipe_tower_rotation_angle", angle },
            { "prime_tower_brim_width", "0" },
            { "filament_multitool_ramming", "0,0" },
            { "wipe_tower_x", "120" },
            { "wipe_tower_y", "60" },
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        REQUIRE(print.has_wipe_tower());
        const std::string gcode = Test::gcode(print);

        REQUIRE(print.wipe_tower_data().wipe_tower_mesh_data.has_value());
        Polygon envelope = print.wipe_tower_data().wipe_tower_mesh_data->bottom;
        envelope.rotate(double(angle) * M_PI / 180.);
        envelope.translate(Point::new_scale(120., 60.));
        const Eigen::Rotation2Dd to_local(-double(angle) * M_PI / 180.);
        const Polygons inner = offset(envelope, -scale_(1.));
        const Polygons outer = offset(envelope, scale_(1.));
        REQUIRE(!outer.empty());
        REQUIRE(!inner.empty());

        // Travels from outside the tower to a point on it (the entries), and how far each runs over the
        // tower's inside.
        double x = 0., y = 0.;
        int    entries = 0, crossing = 0;
        const std::vector<std::string> all_lines = split_lines(gcode);
        for (size_t line_idx = 0; line_idx < all_lines.size(); ++line_idx) {
            const std::string &line = all_lines[line_idx];
            if (line.rfind("G1 ", 0) != 0)
                continue;
            double nx = x, ny = y;
            bool   extrudes = false;
            std::istringstream words(line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3));
            for (std::string w; words >> w;) {
                if (w.size() < 2)
                    continue;
                if (w[0] == 'X' || w[0] == 'Y')
                    (w[0] == 'X' ? nx : ny) = std::atof(w.c_str() + 1);
                else if (w[0] == 'E' && std::atof(w.c_str() + 1) > 0.)
                    extrudes = true;
            }
            const Point from = Point::new_scale(x, y), to = Point::new_scale(nx, ny);
            if (!extrudes && from != to && !envelope.contains(from) && envelope.contains(to)) {
                ++entries;
                double over = 0.;
                for (const Polyline &piece : intersection_pl(Polylines{ Polyline{ from, to } }, inner))
                    over += unscale<double>(piece.length());
                std::string context;
                for (size_t k = line_idx > 40 ? line_idx - 40 : 0; k <= line_idx; ++k)
                    context += all_lines[k] + "\n";
                INFO("entry travel " << x << "," << y << " -> " << nx << "," << ny << " runs " << over << " mm over the tower, after:\n" << context);
                if (gaps) {
                    CHECK(over < 0.5);
                    // A hop from away from the tower (not a move along its edge between two purges) enters
                    // across the entry's wall (tower-local X), not along it.
                    if (!outer.front().contains(from)) {
                        const Vec2d hop = to_local * Vec2d(nx - x, ny - y);
                        CHECK(std::abs(hop.y()) <= 0.05 + 0.1 * std::abs(hop.x()));
                    }
                }
                if (over > 5.)
                    ++crossing;
            }
            x = nx;
            y = ny;
        }
        REQUIRE(entries > 0);
        if (!gaps && angle == 0)
            CHECK(crossing > 0); // stock: the far-side entries hop straight over the tower
    }
}

// The tower entry goes in through the wall's gap, not across the wall beside it. With the purge start
// staggered (wipe_tower_stagger_toolchange_start, on in the U1 profiles) the gap is cut at the staggered
// row (get_all_wall_skip_points), up to 16 rows past where the block starts (tcr.start_pos), and the
// route was aimed at the block start, so the nozzle crossed the wall up to a few mm beside the gap. With
// three filaments a layer has two tool changes and the first lays the wall (finish_layer), so the second
// entry crosses a wall of its own layer; with z_hop 0 the nozzle is at that wall's height.
TEST_CASE("The tower entry crosses the wall only through its gap when the purge start is staggered", "[WipeTower][SkipPoints]")
{
    const int  filaments = GENERATE(2, 3);
    const int  angle     = GENERATE(0, 90);
    DYNAMIC_SECTION(filaments << " filaments, rotation " << angle) {
        DynamicPrintConfig config = wait_for_temp_config(false);
        config.set_num_extruders(filaments);
        config.set_num_filaments(filaments);
        config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(filaments, 1.75);
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(filaments, 0.4);
        config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00", "#0000FF"};
        config.option<ConfigOptionStrings>("filament_colour")->values.resize(filaments);
        config.set_deserialize_strict({
            { "wipe_tower_wall_type", "rectangle" },
            { "wipe_tower_wall_gap", "1" },
            { "wipe_tower_stagger_toolchange_start", "1" },
            { "wipe_tower_rotation_angle", angle },
            { "prime_tower_brim_width", "0" },
            { "filament_multitool_ramming", filaments == 2 ? "0,0" : "0,0,0" },
            { "z_hop", filaments == 2 ? "0,0" : "0,0,0" },
            { "wipe_tower_x", "120" },
            { "wipe_tower_y", "60" },
            { "wall_filament", "1" },
            { "outer_wall_filament", "2" },
            { "sparse_infill_filament", filaments == 2 ? "1" : "3" },
            { "solid_infill_filament", filaments == 2 ? "1" : "3" },
            // Skins on the infill filament, as before the surface filaments followed the walls.
            {"top_surface_filament", filaments == 2 ? "1" : "3"},
            {"bottom_surface_filament", filaments == 2 ? "1" : "3"},
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        REQUIRE(print.has_wipe_tower());
        const std::string gcode = Test::gcode(print);

        REQUIRE(print.wipe_tower_data().wipe_tower_mesh_data.has_value());
        Polygon envelope = print.wipe_tower_data().wipe_tower_mesh_data->bottom;
        envelope.rotate(double(angle) * M_PI / 180.);
        envelope.translate(Point::new_scale(120., 60.));
        BoundingBox near_tower = get_extents(envelope);
        near_tower.offset(scale_(1.));
        const Eigen::Rotation2Dd to_local(-double(angle) * M_PI / 180.);

        struct Move { Vec2d a, b; double z; bool extrudes; };
        std::vector<Move> moves;
        {
            Vec2d  pos(0., 0.);
            double z = 0.;
            for (const std::string &line : split_lines(gcode)) {
                if (line.rfind("G1 ", 0) != 0)
                    continue;
                Vec2d  next     = pos;
                bool   extrudes = false;
                std::istringstream words(line.substr(3, line.find(';') == std::string::npos ? std::string::npos : line.find(';') - 3));
                for (std::string w; words >> w;) {
                    if (w.size() < 2)
                        continue;
                    if (w[0] == 'X' || w[0] == 'Y')
                        (w[0] == 'X' ? next.x() : next.y()) = std::atof(w.c_str() + 1);
                    else if (w[0] == 'Z')
                        z = std::atof(w.c_str() + 1);
                    else if (w[0] == 'E' && std::atof(w.c_str() + 1) > 0.)
                        extrudes = true;
                }
                if (next != pos)
                    moves.push_back({ pos, next, z, extrudes });
                pos = next;
            }
        }
        auto on_tower = [&near_tower](const Vec2d &p) { return near_tower.contains(Point::new_scale(p.x(), p.y())); };
        // Each layer's tower wall: the tower's lines along the edges of the box round that layer's tower
        // lines, in tower-local axes (a rectangle wall).
        std::map<long, std::vector<const Move *>> tower_lines;
        for (const Move &m : moves)
            if (m.extrudes && on_tower(m.a) && on_tower(m.b))
                tower_lines[std::lround(m.z * 1000.)].push_back(&m);
        auto wall_of = [&](long layer) {
            std::vector<std::pair<Vec2d, Vec2d>> wall;
            BoundingBoxf box;
            for (const Move *m : tower_lines[layer]) {
                box.merge(to_local * m->a);
                box.merge(to_local * m->b);
            }
            auto on_edge = [&box](const Vec2d &p) {
                return std::min({ std::abs(p.x() - box.min.x()), std::abs(p.x() - box.max.x()), std::abs(p.y() - box.min.y()),
                                  std::abs(p.y() - box.max.y()) }) < 0.05;
            };
            for (const Move *m : tower_lines[layer]) {
                const Vec2d a = to_local * m->a, b = to_local * m->b;
                if (on_edge(a) && on_edge(b) && (std::abs(a.x() - b.x()) < 0.05 || std::abs(a.y() - b.y()) < 0.05))
                    wall.emplace_back(m->a, m->b);
            }
            return wall;
        };
        auto crosses = [](const Vec2d &p, const Vec2d &q, const Vec2d &a, const Vec2d &b, Vec2d &at) {
            const Vec2d  r = q - p, s = b - a;
            const double den = cross2(r, s);
            if (std::abs(den) < 1e-12)
                return false;
            const double t = cross2(Vec2d(a - p), s) / den, u = cross2(Vec2d(a - p), r) / den;
            at = p + t * r;
            return t > 1e-6 && t < 1. - 1e-6 && u > 1e-6 && u < 1. - 1e-6;
        };

        // The entries: runs of travels from off the tower to the tower, then extruding on it. Each one's
        // crossings of that layer's wall.
        int entries = 0, across_the_wall = 0;
        for (size_t i = 0; i < moves.size(); ++i) {
            if (moves[i].extrudes || on_tower(moves[i].a))
                continue;
            size_t k = i;
            while (k < moves.size() && !moves[k].extrudes)
                ++k;
            if (k == moves.size() || !on_tower(moves[k].a) || !on_tower(moves[k].b)) {
                i = k;
                continue;
            }
            ++entries;
            const long layer = std::lround(moves[k].z * 1000.);
            for (const auto &[a, b] : wall_of(layer))
                for (size_t j = i; j < k; ++j) {
                    Vec2d at;
                    if (crosses(moves[j].a, moves[j].b, a, b, at)) {
                        ++across_the_wall;
                        INFO("layer z " << moves[k].z << ": the travel " << moves[j].a.transpose() << " -> " << moves[j].b.transpose()
                                        << " at z " << moves[j].z << " crosses the wall line " << a.transpose() << " -> " << b.transpose()
                                        << " at " << at.transpose());
                        CHECK(false);
                    }
                }
            i = k;
        }
        REQUIRE(entries > 0);
        CHECK(across_the_wall == 0);
    }
}

// Orca #16789: the Type1 tower's HEIGHT/WIDTH tags keep a decimal point in any locale.

// Switches this thread's numeric locale to one whose decimal separator is a comma,
// when the host has one installed. Edge has no shared helper; keep it in this file.
// On Unix, apply() uses uselocale so it overrides a CNumericLocalesSetter already
// on the stack (setlocale alone would not: the setter holds the thread locale at C).
struct CommaNumericLocale
{
#ifdef _WIN32
    bool apply()
    {
        static const char *const names[] = {"de-DE", "German_Germany.1252", "German", "fr-FR", "French"};
        for (const char *name : names)
            if (std::setlocale(LC_NUMERIC, name) != nullptr)
                return true;
        return false;
    }
#else
    locale_t locale{(locale_t) 0};

    bool apply()
    {
        static const char *const names[] = {"de_DE.UTF-8", "de_DE.utf8", "de_DE", "fr_FR.UTF-8", "fr_FR"};
        for (const char *name : names) {
            if ((locale = newlocale(LC_NUMERIC_MASK, name, (locale_t) 0)) == (locale_t) 0)
                continue;
            uselocale(locale);
            return true;
        }
        return false;
    }

    // Freed once the setters around apply() have put the thread's own locale back.
    ~CommaNumericLocale()
    {
        if (locale != (locale_t) 0)
            freelocale(locale);
    }

    CommaNumericLocale()                                      = default;
    CommaNumericLocale(const CommaNumericLocale &)            = delete;
    CommaNumericLocale &operator=(const CommaNumericLocale &) = delete;
#endif
};

static DynamicPrintConfig wipe_tower_prime_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    // Edge: laid out with Orca's old flush_multiplier default (0.3; 1.0 since the per-printer multiplier).
    config.set_key_value("flush_multiplier", new ConfigOptionFloat(0.3));
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionFloats>("wipe_tower_x")->values      = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values      = {15.};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.set_deserialize_strict({
        {"skirt_loops",                0},
        {"brim_type",                  "no_brim"},
        {"machine_start_gcode",        ""},
        {"machine_end_gcode",          ""},
        {"wipe_tower_wall_type",       "rectangle"},
        {"layer_height",               0.3},
        {"initial_layer_print_height", 0.3},
        {"gcode_flavor",               "klipper"},
    });
    return config;
}

// init_print's auto_assign_extruders writes volume extruder=1, and that stamp overwrites
// print-level wall/infill filaments. Set the feature filaments on the volume after that
// so both tools actually print. Walls filament 2, infill filament 1, matching Orca #17204.
static void set_object_filaments(ModelObject *object, int wall, int infill)
{
    object->config.set("wall_filament", wall);
    object->config.set("outer_wall_filament", wall);
    object->config.set("sparse_infill_filament", infill);
    object->config.set("solid_infill_filament", infill);
    object->config.set("top_surface_filament", infill);
    object->config.set("bottom_surface_filament", infill);
    if (object->volumes.empty())
        return;
    ModelVolume *volume = object->volumes.front();
    volume->config.set("extruder", 0);
    volume->config.set("wall_filament", wall);
    volume->config.set("outer_wall_filament", wall);
    volume->config.set("sparse_infill_filament", infill);
    volume->config.set("solid_infill_filament", infill);
    volume->config.set("top_surface_filament", infill);
    volume->config.set("bottom_surface_filament", infill);
}

static void set_both_filaments(Model &model)
{
    for (ModelObject *object : model.objects)
        set_object_filaments(object, 2, 1);
}

TEST_CASE("The wipe tower's flow tags keep a decimal point in a comma-decimal locale", "[WipeTower]")
{
    const bool is_bbl = GENERATE(false, true);
    CAPTURE(is_bbl);
    const bool previous_bbl = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl([previous_bbl] { GCodeProcessor::s_IsBBLPrinter = previous_bbl; });
    // GCodeProcessor parses these values with the C locale: a comma makes it log an error and
    // ignore the tag, leaving the extrusion width and height it assumes to its own defaults.
    CommaNumericLocale    comma;
    CNumericLocalesSetter restore;
    if (!comma.apply() || is_decimal_separator_point()) {
        // Catch2 v2 has no SKIP(). Succeed-and-return is the skip this suite uses
        // (see test_printgcode.cpp): the case does not fail, and NoAssertions does not fire.
        SUCCEED("skipped: no locale with a comma decimal separator is installed");
        return;
    }
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({{"wipe_tower_type", "type1"}});
    Print print;
    print.is_BBL_printer() = is_bbl;
    Model model;
    ModelObject *first = model.add_object();
    first->name        = "cube-a.stl";
    first->add_volume(mesh(TestMesh::cube_20x20x20));
    first->add_instance()->set_offset(Vec3d(80., 40., 0.));
    first->ensure_on_bed();
    ModelObject *second = model.add_object();
    second->name        = "cube-b.stl";
    second->add_volume(mesh(TestMesh::cube_20x20x20));
    second->add_instance()->set_offset(Vec3d(120., 40., 0.));
    second->ensure_on_bed();
    second->volumes.front()->config.set("extruder", 2);
    print.apply(model, config);
    print.is_BBL_printer() = is_bbl;
    print.apply(model, config);
    print.set_status_silent();
    print.process();
    std::string tower_gcode;
    for (const auto &layer : print.wipe_tower_data().tool_changes)
        for (const auto &change : layer)
            tower_gcode += change.gcode;
    REQUIRE_FALSE(tower_gcode.empty());
    // The width and height tags are both written by the writer's constructor, before the
    // tower's start tag, so scan the complete tower blocks without the model's tags.
    const std::string height_tag = is_bbl ? "; LAYER_HEIGHT: " : ";HEIGHT:";
    const std::string width_tag  = is_bbl ? "; LINE_WIDTH: " : ";WIDTH:";
    size_t            heights    = 0;
    size_t            widths     = 0;
    std::istringstream lines(tower_gcode);
    for (std::string line; std::getline(lines, line);) {
        const bool is_height = line.compare(0, height_tag.size(), height_tag) == 0;
        const bool is_width  = line.compare(0, width_tag.size(), width_tag) == 0;
        if (!is_height && !is_width)
            continue;
        if (is_height)
            ++heights;
        else
            ++widths;
        if (line.find(',') != std::string::npos)
            FAIL_CHECK(line);
    }
    CHECK(heights > 0);
    CHECK(widths > 0);
    // Six decimals match std::to_string / "%.6f". A later switch to default
    // float_to_string_decimal_point (six significant digits) would still pass
    // the comma scan on "0.3" and break C-locale G-code identity.
    CHECK(tower_gcode.find(height_tag + "0.300000") != std::string::npos);
}

TEST_CASE("Tower consumption is classified separately for each printer kind", "[WipeTower][Regression]")
{
    const auto row = GENERATE(table<bool, const char *>({
        {false, "type1"}, {false, "type2"}, {true, "type1"}
    }));
    const bool is_bbl = std::get<0>(row);
    const char *tower_type = std::get<1>(row);
    CAPTURE(is_bbl, tower_type);
    const bool previous_bbl = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl([previous_bbl] { GCodeProcessor::s_IsBBLPrinter = previous_bbl; });

    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({{"wipe_tower_type", tower_type}});
    Print print;
    print.is_BBL_printer() = is_bbl;
    Model model;
    ModelObject *first = model.add_object();
    first->name        = "cube-a.stl";
    first->add_volume(mesh(TestMesh::cube_20x20x20));
    first->add_instance()->set_offset(Vec3d(80., 40., 0.));
    first->ensure_on_bed();
    ModelObject *second = model.add_object();
    second->name        = "cube-b.stl";
    second->add_volume(mesh(TestMesh::cube_20x20x20));
    second->add_instance()->set_offset(Vec3d(120., 40., 0.));
    second->ensure_on_bed();
    second->volumes.front()->config.set("extruder", 2);
    print.apply(model, config);
    print.is_BBL_printer() = is_bbl;
    print.apply(model, config);
    print.set_status_silent();

    GCodeProcessor::s_IsBBLPrinter = !is_bbl;
    print.process();

    GCodeProcessorResult result;
    gcode(print, result);
    const auto &statistics = result.print_statistics;
    REQUIRE(statistics.wipe_tower_volumes_per_extruder.size() == 2);
    for (size_t filament_id : {size_t(0), size_t(1)}) {
        CAPTURE(filament_id);
        REQUIRE(statistics.wipe_tower_volumes_per_extruder.count(filament_id) == 1);
        CHECK(statistics.wipe_tower_volumes_per_extruder.at(filament_id) > 0.);
        REQUIRE(statistics.model_volumes_per_extruder.count(filament_id) == 1);
        CHECK(statistics.model_volumes_per_extruder.at(filament_id) > 0.);
    }
}

// Two cubes at 0.2 mm layers with precise Z height on: the 20 mm cube stays on the 0.2 mm grid, and
// precise Z height spreads the other's gap to `short_height` over its last five layers, moving them
// off the grid. Slices and exports the plate; the emitter throws if it loses step with the tower.
// Both filaments print on every layer of both cubes (walls 2, infill 1), matching Orca #17204, so
// every off-grid layer has a wipe tower and join_layer can fire. A second apply after the volume
// filament stamp is what keeps enable_prime_tower: the first apply from init_print still sees one
// volume extruder and normalize_fdm_2 would otherwise clear it.
static std::string slice_precise_z_objects(DynamicPrintConfig config, const char *tower_type, const std::vector<double> &heights, Print &print)
{
    config.set_deserialize_strict({
        {"precise_z_height", "1"},
        {"wipe_tower_type", tower_type},
        {"wipe_tower_x", "15"},
        {"wipe_tower_y", "15"},
        {"wall_filament", "2"},
        {"outer_wall_filament", "2"},
        {"sparse_infill_filament", "1"},
        {"solid_infill_filament", "1"},
        // Type2 reserves ramming depth that Type1 (Bambu) does not; the sliver
        // join assertion is on wipe depth staying under 30 mm, not ramming.
        {"enable_filament_ramming", "0"},
    });
    const bool is_bbl = std::string(tower_type) == "type1";
    Model model;
    std::vector<TriangleMesh> meshes;
    for (double height : heights)
        meshes.emplace_back(TriangleMesh(make_cube(20., 20., height)));
    init_print(std::move(meshes), print, model, config);
    set_both_filaments(model);
    print.is_BBL_printer() = is_bbl;
    print.apply(model, config);
    REQUIRE(print.has_wipe_tower());
    std::string out;
    REQUIRE_NOTHROW(out = gcode(print));
    CHECK_FALSE(out.empty());
    return out;
}

static std::string slice_precise_z_pair(DynamicPrintConfig config, const char *tower_type, double short_height, Print &print)
{
    return slice_precise_z_objects(std::move(config), tower_type, {20., short_height}, print);
}

static std::vector<double> tower_extrusion_z(const std::string &gcode)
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

static size_t count_joined_layers(const Print &print)
{
    size_t joined = 0;
    for (const LayerTools &lt : print.wipe_tower_data().tool_ordering)
        joined += lt.joins_wipe_tower_layer_below() ? 1 : 0;
    return joined;
}

TEST_CASE("A layer less than the minimum layer height above another prints its tool changes on the tower layer below", "[WipeTower]")
{
    const char  *tower_type   = GENERATE("type1", "type2");
    const double short_height = GENERATE(10.004, 10.15);
    CAPTURE(tower_type, short_height);
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({{"min_layer_height", "0.07"}, {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"}});

    Print print;
    const std::string out = slice_precise_z_pair(config, tower_type, short_height, print);

    CHECK(count_joined_layers(print) > 0);
    std::vector<double> tower_layer_z;
    for (const LayerTools &lt : print.wipe_tower_data().tool_ordering)
        if (lt.joins_wipe_tower_layer_below())
            CHECK(lt.print_z - lt.wipe_tower_print_z < 0.07);
        else if (lt.has_wipe_tower)
            tower_layer_z.emplace_back(lt.print_z);
    CHECK(print.wipe_tower_data().depth < 30.f);

    const std::vector<double> zs = tower_extrusion_z(out);
    REQUIRE_FALSE(zs.empty());
    size_t off_layer = 0;
    for (double z : zs)
        if (std::none_of(tower_layer_z.begin(), tower_layer_z.end(), [z](double t) { return std::abs(z - t) < 0.002; }))
            ++off_layer;
    CHECK(off_layer == 0);

    BoundingBox tower_box(print.first_layer_wipe_tower_corners());
    tower_box.offset(scaled(5.));
    size_t descents = 0, off_tower = 0;
    double layer_z  = 0.;
    GCodeReader parser;
    parser.parse_buffer(out, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        // Type1 on a Bambu printer writes "; Z_HEIGHT:", everyone else writes ";Z:".
        if (raw.rfind(";Z:", 0) == 0)
            layer_z = std::stod(std::string(raw.substr(3)));
        else if (raw.rfind("; Z_HEIGHT:", 0) == 0)
            layer_z = std::stod(std::string(raw.substr(11)));
        else if (line.has_z() && ! line.has_x() && ! line.has_y() && line.z() < layer_z - 1e-3) {
            ++descents;
            if (! tower_box.contains(Point(scaled(self.x()), scaled(self.y())))) {
                INFO("descent to Z " << line.z() << " at X " << self.x() << " Y " << self.y() << ", layer Z " << layer_z);
                ++off_tower;
            }
        }
    });
    CHECK(descents > 0);
    CHECK(off_tower == 0);
}

TEST_CASE("A run of joined layers never spans more than the minimum layer height", "[WipeTower]")
{
    // Three cubes with precise Z height: near the top the 10.05 and 10.1 mm cubes' layers sit 0.04 to
    // 0.05 mm apart, each under the 0.07 mm minimum but together over it. Measuring each gap from the
    // layer just below instead of from the tower layer chained them all onto one tower layer, and the
    // next tower layer came out up to a whole layer too thick. The gap counts from the tower layer.
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({{"min_layer_height", "0.07"}, {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"}});

    Print print;
    slice_precise_z_objects(config, tower_type, {20., 10.05, 10.1}, print);

    CHECK(count_joined_layers(print) > 0);
    for (const LayerTools &lt : print.wipe_tower_data().tool_ordering) {
        if (lt.joins_wipe_tower_layer_below()) {
            INFO("joined layer at " << lt.print_z << " onto the tower layer at " << lt.wipe_tower_print_z);
            CHECK(lt.print_z - lt.wipe_tower_print_z < 0.07);
        } else if (lt.has_wipe_tower) {
            INFO("tower layer at " << lt.print_z);
            CHECK(lt.wipe_tower_layer_height < 0.2 + 0.07);
        }
    }
}

TEST_CASE("Layers sliced at the printer's minimum layer height keep their own tower layers", "[WipeTower]")
{
    const char *tower_type = GENERATE("type1", "type2");
    CAPTURE(tower_type);
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({
        {"layer_height", "0.08"},
        {"initial_layer_print_height", "0.08"},
        {"min_layer_height", "0.08"},
        {"wipe_tower_type", tower_type},
    });

    Print print;
    Model model;
    config.set_deserialize_strict({
        {"wall_filament", "2"},
        {"outer_wall_filament", "2"},
        {"sparse_infill_filament", "1"},
        {"solid_infill_filament", "1"},
    });
    init_print({make_cube(20., 20., 20.)}, print, model, config);
    set_both_filaments(model);
    print.is_BBL_printer() = std::string(tower_type) == "type1";
    print.apply(model, config);
    REQUIRE(print.has_wipe_tower());
    REQUIRE_NOTHROW(gcode(print));
    CHECK(count_joined_layers(print) == 0);
}

TEST_CASE("A joined layer that keeps its filament leaves finishing the tower layer to the one that changed", "[WipeTower]")
{
    const char *tower_type = GENERATE("type1", "type2");
    const int   filament   = GENERATE(1, 2);
    CAPTURE(tower_type, filament);
    DynamicPrintConfig config = wipe_tower_prime_config();

    Print print;
    Model model;
    config.set_deserialize_strict({
        {"precise_z_height", "1"},
        {"wipe_tower_type", tower_type},
        {"min_layer_height", "0.07"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_filament", "2"},
        {"outer_wall_filament", "2"},
        {"sparse_infill_filament", "1"},
        {"solid_infill_filament", "1"},
    });
    init_print({make_cube(20., 20., 20.), make_cube(20., 20., 10.004)}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    // The 20 mm cube prints both filaments on every layer; the short one only `filament`.
    // Setting both objects to filament 1 used to make normalize_fdm_2 clear the tower.
    set_object_filaments(model.objects[0], 2, 1);
    set_object_filaments(model.objects[1], filament, filament);
    print.is_BBL_printer() = std::string(tower_type) == "type1";
    print.apply(model, config);
    REQUIRE(print.has_wipe_tower());
    REQUIRE_NOTHROW(gcode(print));

    size_t       keeps_filament = 0;
    unsigned int last           = (unsigned int) -1;
    for (const LayerTools &lt : print.wipe_tower_data().tool_ordering) {
        if (lt.joins_wipe_tower_layer_below() && lt.extruders.size() == 1 && lt.extruders.front() == last)
            ++keeps_filament;
        if (! lt.extruders.empty())
            last = lt.extruders.back();
    }
    CHECK(keeps_filament > 0);
}

TEST_CASE("Smooth timelapse prints each tower layer's wall once when a layer joins it", "[WipeTower]")
{
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({
        {"timelapse_type", "1"},
        {"min_layer_height", "0.07"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
    });

    Print print;
    slice_precise_z_pair(config, "type1", 10.004, print);
    CHECK(count_joined_layers(print) > 0);
}

TEST_CASE("The final purge travel lifts before moving even with z_hop_when_prime off", "[WipeTower]")
{
    // Snapmaker #1150: z_hop_when_prime gates the lift on a normal tower approach. The final
    // purge is not a tool change (new_extruder_id < 0), so with that flag off the nozzle used
    // to travel to the tower at print height. Type2 is the path that still emits the purge.
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({
        {"wipe_tower_type", "type2"},
        {"z_hop_when_prime", "0,0"},
        {"z_hop_types", "Normal Lift,Normal Lift"},
        {"z_hop", "0.4,0.4"},
        // travel_to() and retract()'s "lift Z" comments are omitted unless this is on.
        {"gcode_comments", "1"},
        {"enable_filament_ramming", "1"},
    });
    Print print;
    Model model;
    ModelObject *first = model.add_object();
    first->name        = "cube-a.stl";
    first->add_volume(mesh(TestMesh::cube_20x20x20));
    first->add_instance()->set_offset(Vec3d(80., 40., 0.));
    first->ensure_on_bed();
    ModelObject *second = model.add_object();
    second->name        = "cube-b.stl";
    second->add_volume(mesh(TestMesh::cube_20x20x20));
    second->add_instance()->set_offset(Vec3d(120., 40., 0.));
    second->ensure_on_bed();
    second->volumes.front()->config.set("extruder", 2);
    print.is_BBL_printer() = false;
    print.apply(model, config);
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE(print.has_wipe_tower());
    const std::string out = gcode(print);
    REQUIRE_FALSE(out.empty());

    const size_t last_travel = out.rfind("Travel to a Wipe Tower");
    REQUIRE(last_travel != std::string::npos);
    // retract() only arms the hop; the dedicated Z move is written on the next travel as
    // "lift Z" / "normal lift Z", immediately before this comment.
    const size_t from   = last_travel > 400 ? last_travel - 400 : 0;
    const std::string window = out.substr(from, last_travel - from);
    CHECK(window.find("lift Z") != std::string::npos);
}

// A single extruder multi-material print with two filaments whose ram sets pressure advance to
// ramming_pressure_advance_value (enable_change_pressure_when_wiping).
static std::string slice_ramming_pressure_advance(const std::vector<std::pair<std::string, std::string>> &keys)
{
    DynamicPrintConfig config = wipe_tower_prime_config();
    config.set_deserialize_strict({
        {"wipe_tower_type", "type2"},
        {"gcode_flavor", "marlin2"},
        {"enable_filament_ramming", "1"},
        {"enable_change_pressure_when_wiping", "1"},
        {"ramming_pressure_advance_value", "0.02"},
        {"pressure_advance", "0.05,0.06"},
    });
    for (const auto &[key, value] : keys)
        config.set_deserialize_strict(key, value);
    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube.stl";
    object->add_volume(mesh(TestMesh::cube_20x20x20));
    object->add_instance()->set_offset(Vec3d(100., 100., 0.));
    object->ensure_on_bed();
    print.is_BBL_printer() = false;
    print.apply(model, config);
    set_both_filaments(model);
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE(print.has_wipe_tower());
    return gcode(print);
}

// The K values of the M900 lines, in order.
static std::vector<std::string> m900_values(const std::string &gcode)
{
    std::vector<std::string> values;
    for (const std::string &line : split_lines(gcode))
        if (line.rfind("M900 K", 0) == 0)
            values.emplace_back(line.substr(6, line.find_first_of(" ;", 6) - 6));
    return values;
}

TEST_CASE("The ram changes a pressure advance that the filament start G-code sets", "[WipeTower][RammingPressureAdvance]")
{
    // Prusa's profiles: the filament start G-code sets pressure advance after every tool change,
    // so the ram keeps its own value as upstream does. The tower writes it with four decimals like
    // the G-code writer, not std::to_string's six.
    const std::string out = slice_ramming_pressure_advance({
        {"enable_pressure_advance", "0,0"},
        {"filament_start_gcode", "\"M900 K0.04\";\"M900 K0.04\""},
    });
    const std::vector<std::string> values = m900_values(out);
    CHECK(std::count(values.begin(), values.end(), "0.0200") > 0);
    CHECK(std::count(values.begin(), values.end(), "0.04") > 0);
}

// The ram sets ramming_pressure_advance_value and nothing set it back: a filament whose pressure
// advance lives in the firmware or the machine start G-code kept the ramming value for the rest of
// the print. The tower now changes it only when the slicer's G-code sets it again, and returns a
// profile's own value once the filament is unloaded.
TEST_CASE("The ram's pressure advance is set back to the filament's own value", "[WipeTower][RammingPressureAdvance]")
{
    const std::string out = slice_ramming_pressure_advance({{"enable_pressure_advance", "1,1"}});
    const std::vector<std::string> lines = split_lines(out);
    int rams = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find("; CP TOOLCHANGE START") == std::string::npos)
            continue;
        size_t end = i;
        while (end < lines.size() && lines[end].find("; CP TOOLCHANGE END") == std::string::npos)
            ++end;
        // The tool rammed out is the one active before the block.
        int old_tool = -1;
        for (size_t j = i; j-- > 0;)
            if (is_tool_line(lines[j])) {
                old_tool = std::stoi(lines[j].substr(1));
                break;
            }
        std::vector<std::string> block_values;
        size_t                   tool_line = end;
        for (size_t j = i; j < end; ++j) {
            if (is_tool_line(lines[j])) {
                tool_line = j;
                break;
            }
            if (lines[j].rfind("M900 K", 0) == 0)
                block_values.emplace_back(lines[j].substr(6));
        }
        if (block_values.empty() || old_tool < 0 || tool_line == end)
            continue;
        ++rams;
        CAPTURE(i, old_tool);
        // Four decimals, as the G-code writer's own pressure advance.
        CHECK(block_values.front() == "0.0200");
        // Before the tool change: back to the rammed filament's own value.
        CHECK(block_values.back() == (old_tool == 0 ? "0.0500" : "0.0600"));
    }
    CHECK(rams > 0);
}

TEST_CASE("The ram leaves a pressure advance the slicer does not set alone", "[WipeTower][RammingPressureAdvance]")
{
    // No profile value and no pressure advance command in the slicer's G-code: the printer's own
    // value could never be restored, so the ram must not change it.
    const std::string out = slice_ramming_pressure_advance({{"enable_pressure_advance", "0,0"}});
    REQUIRE(out.find("; CP TOOLCHANGE UNLOAD") != std::string::npos);
    CHECK(m900_values(out).empty());
}

// Orca #17439, adapted: Edge validates the tower against each nozzle's ExtruderAreas rather than
// Orca's get_shared_poly. Areas that share nothing used to leave an inverted AABB / a crash; they
// now refuse the tower instead of asking the user to move it.

// Two nozzles over a 200 mm bed, nozzle 1 reaching x up to `left_max` and nozzle 2 x from `right_min`,
// with a cube in each nozzle's area and, when `filaments` is 2, a prime tower at (30, 150).
static StringObjectException validate_on_two_nozzle_areas(double left_max, double right_min, unsigned int filaments)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(filaments);
    config.option<ConfigOptionFloats>("filament_diameter")->values.assign(filaments, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
    config.option<ConfigOptionStrings>("filament_colour")->values.assign(filaments, "#FF0000");
    if (filaments > 1)
        config.option<ConfigOptionStrings>("filament_colour")->values[1] = "#00FF00";
    config.option<ConfigOptionInts>("printer_extruder_id", true)->values         = { 1, 2 };
    config.option<ConfigOptionStrings>("printer_extruder_variant", true)->values = { "Direct Drive Standard", "Direct Drive Standard" };
    config.option<ConfigOptionBool>("enable_prime_tower")->value                 = filaments > 1;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value     = false;
    config.option<ConfigOptionString>("layer_change_gcode")->value               = "G92 E0";
    config.option<ConfigOptionFloats>("wipe_tower_x")->values                    = { 30. };
    config.option<ConfigOptionFloats>("wipe_tower_y")->values                    = { 150. };
    config.option<ConfigOptionPoints>("printable_area")->values = { { 0., 0. }, { 200., 0. }, { 200., 200. }, { 0., 200. } };
    config.set_deserialize_strict({
        { "filament_map_mode", "Manual" },
        { "filament_map",      filaments == 2 ? "1,2" : "1" },
        { "brim_type",         "no_brim" },
        { "skirt_loops",       "0" },
    });
    config.set_key_value("extruder_printable_area", new ConfigOptionPointsGroups(std::vector<Vec2ds>{
        { { 0., 0. }, { left_max, 0. }, { left_max, 200. }, { 0., 200. } },
        { { right_min, 0. }, { 200., 0. }, { 200., 200. }, { right_min, 200. } } }));

    Model model;
    auto add_cube = [&](double x, int filament) {
        ModelObject *object = model.add_object();
        object->add_volume(mesh(TestMesh::cube_20x20x20));
        object->add_instance()->set_offset(Vec3d(x, 20., 0.));
        object->ensure_on_bed();
        object->config.set("extruder", filament);
    };
    add_cube(20., 1);
    if (filaments == 2)
        add_cube(std::min(180., right_min + 20.), 2);

    Print print;
    print.apply(model, config);
    REQUIRE(print.has_wipe_tower() == (filaments == 2));
    return print.validate();
}

TEST_CASE("A prime tower is rejected when the extruders share no printable area", "[WipeTower]")
{
    SECTION("areas that overlap under the tower accept it") {
        CHECK(validate_on_two_nozzle_areas(150., 10., 2).string.empty());
    }
    SECTION("areas that only touch leave the tower nowhere to go") {
        const std::string error = validate_on_two_nozzle_areas(100., 100., 2).string;
        CHECK_THAT(error, Catch::Matchers::Contains("share no common area"));
        CHECK_THAT(error, !Catch::Matchers::Contains("Move the prime tower"));
    }
    SECTION("one filament inside its nozzle's area needs no tower and is accepted") {
        CHECK(validate_on_two_nozzle_areas(100., 100., 1).string.empty());
    }
}

// ---------------------------------------------------------------------------------------------------
// OrcaSlicer #18464: retract and lift when the Type 2 wipe tower travels across itself between a tool
// change and the layer's finishing pass. Ported onto Edge's keys and harness (no multifilament_config
// / cube() helpers). #18433 is not on Edge, so the finish-then-change case without ramming only checks
// that this crossing stays retracted; it does not require the arrival un-retract to be skipped.

static DynamicPrintConfig crossing_multifilament_config(unsigned int filaments,
                                                        std::initializer_list<ConfigBase::SetDeserializeItem> extra)
{
    static const char *palette[] = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    std::string diameters, colours, nozzles, flush;
    for (unsigned int i = 0; i < filaments; ++i) {
        diameters += (i ? "," : "") + std::string("1.75");
        nozzles   += (i ? "," : "") + std::string("0.4");
        colours   += (i ? ";" : "") + std::string(palette[i % 4]);
        for (unsigned int j = 0; j < filaments; ++j)
            flush += ((i || j) ? "," : "") + std::string(i == j ? "0" : "280");
    }
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(filaments);
    config.set_deserialize_strict({ { "filament_diameter", diameters }, { "filament_colour", colours },
                                    { "nozzle_diameter", nozzles }, { "flush_volumes_matrix", flush } });
    const auto &defaults = FullPrintConfig::defaults();
    for (const char *key : { "filament_type", "filament_vendor", "filament_start_gcode", "nozzle_temperature",
                             "nozzle_temperature_initial_layer" })
        static_cast<ConfigOptionVectorBase *>(config.option(key, true))->resize(filaments, defaults.option(key));
    config.set_deserialize_strict(extra);
    return config;
}

// Three filaments, so every layer changes the tool twice. The layer finish follows the first change and
// starts above the box of the second, on the side its purge starts from: across the tower from where
// the first purge ended, as on a user's toolchanger print.
static DynamicPrintConfig two_changes_per_layer_config(bool semm)
{
    return crossing_multifilament_config(3, {
        { "sparse_infill_filament",         "1"      },
        { "solid_infill_filament",          "1"      },
        { "top_surface_filament",           "1"      },
        { "bottom_surface_filament",        "1"      },
        { "wall_filament",                  "2"      },
        { "outer_wall_filament",            "3"      },
        { "enable_prime_tower",             "1"      },
        { "wipe_tower_type",                "type2"  },
        { "wipe_tower_x",                   "50"     },
        { "wipe_tower_y",                   "50"     },
        { "layer_height",                   "0.3"    },
        { "gcode_flavor",                   "marlin" },
        { "single_extruder_multi_material", semm ? "1" : "0" },
        { "enable_filament_ramming",        semm ? "1" : "0" },
        { "nozzle_diameter",                semm ? "0.4" : "0.4,0.4,0.4" },
        { "change_filament_gcode",          toolchange_mark },
        { "gcode_comments",                 "1"      } });
}

static DynamicPrintConfig tower_arrival_config(bool semm, bool ramming)
{
    DynamicPrintConfig config = crossing_multifilament_config(2, {
        { "sparse_infill_filament",         "1"      },
        { "solid_infill_filament",          "1"      },
        { "top_surface_filament",           "1"      },
        { "bottom_surface_filament",        "1"      },
        { "outer_wall_filament",            "2"      },
        { "wall_filament",                  "2"      },
        { "enable_prime_tower",             "1"      },
        { "wipe_tower_type",                "type2"  },
        { "wipe_tower_x",                   "50"     },
        { "wipe_tower_y",                   "50"     },
        { "layer_height",                   "0.3"    },
        { "gcode_flavor",                   "marlin" },
        { "single_extruder_multi_material", semm ? "1" : "0" },
        { "enable_filament_ramming",        (semm && ramming) ? "1" : "0" },
        { "nozzle_diameter",                semm ? "0.4" : "0.4,0.4" },
        { "filament_multitool_ramming",     (!semm && ramming) ? "1,1" : "0,0" },
        { "tool_change_on_wipe_tower",      "1"      },
        { "change_filament_gcode",          toolchange_mark },
        { "gcode_comments",                 "1"      } });
    return config;
}

// The first G-code line where a filament is primed past where it was retracted from, retracted
// past `max_retraction`, or extruded while retracted; empty if there is none. With
// `filament_per_tool` each tool keeps its filament's retraction over a change. G10 and G11 move it
// by one millimetre, the length the writer counts for a firmware retraction.
static std::string first_unbalanced_retraction(const std::string &gcode, double max_retraction, bool filament_per_tool)
{
    std::string         unbalanced;
    std::vector<double> retracted(10, 0.);
    size_t              tool = 0;
    GCodeReader         parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string &raw = line.raw();
        if (filament_per_tool && raw.size() > 1 && raw[0] == 'T' && raw[1] >= '0' && raw[1] <= '9') {
            tool = size_t(raw[1] - '0');
            return;
        }
        double e = 0.;
        if (line.cmd_is("G10"))
            e = -1.;
        else if (line.cmd_is("G11"))
            e = 1.;
        else if ((line.cmd_is("G0") || line.cmd_is("G1")) && line.has_e())
            e = line.dist_E(self);
        else
            return;
        const bool extrudes       = e > 0. && (line.has_x() || line.has_y());
        double    &tool_retracted = retracted[tool];
        if (!extrudes)
            tool_retracted -= e;
        if (unbalanced.empty() && (tool_retracted < -1e-3 || tool_retracted > max_retraction + 1e-3 || (extrudes && tool_retracted > 1e-3)))
            unbalanced = raw;
    });
    return unbalanced;
}

// The G-code of `meshes` sliced under `config`, and the footprint of the tower with 1 mm around it.
static std::pair<std::string, BoundingBox> slice_with_tower_footprint(std::vector<TriangleMesh> &&meshes, const DynamicPrintConfig &config,
                                                                      bool arrange = true)
{
    Print print;
    Model model;
    init_print(std::move(meshes), print, model, config, false, arrange);
    print.apply(model, config); // see upstream slice_with_prime_tower: a second apply keeps the tower
    std::string out = gcode(print);
    BoundingBox footprint(print.first_layer_wipe_tower_corners());
    footprint.offset(scaled(1.));
    return { std::move(out), footprint };
}

// WipeTower2's travel from a tool change to the layer finish, or from the layer finish to a tool
// change: a travel over the tower, without the comment of a G-code generator travel, followed by
// the header of the next tower block before any other move in XY. The moves without XY around it
// are 'r' a retraction, 'u' an unretraction, 'l' a lift and 'd' a move down; those after it are
// taken up to the next move in XY or the change G-code (toolchange_mark), whichever comes first.
struct TowerCrossing
{
    double      length          = 0.;
    std::string before;               // since the previous move in XY
    std::string after;                // up to the next move in XY
    double      retracted       = 0.; // by the moves before it
    double      unretracted     = 0.; // by the moves after it
    double      lift            = 0.; // Z of the travel above the previous move in XY
    double      return_z        = 0.; // Z of the next move in XY above the previous move in XY
    double      layer_z         = 0.; // Z of the object layer
    double      tower_z         = 0.; // Z of the previous move in XY
    double      feedrate_after  = 0.; // F in effect at the next move in XY
    bool        resets_feedrate = false;
    bool        change_follows  = false;
};

static std::vector<TowerCrossing> tower_crossings(const std::string &gcode, const BoundingBox &footprint)
{
    std::vector<TowerCrossing> crossings;
    TowerCrossing              pending;
    bool                       is_pending = false, confirmed = false, in_tower = false;
    std::string                events;
    double                     retracted = 0., layer_z = 0., xy_z = 0.;
    const auto on_tower = [&footprint](double x, double y) { return footprint.contains(Point(scaled(x), scaled(y))); };
    GCodeReader parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string &raw = line.raw();
        if (raw.rfind(";Z:", 0) == 0) {
            layer_z = std::stod(raw.substr(3));
            return;
        }
        if (raw.rfind(";TYPE:", 0) == 0) {
            in_tower   = raw.find("Prime tower") != std::string::npos;
            confirmed  = is_pending && in_tower;
            is_pending = confirmed;
            return;
        }
        if (raw.find("; CP TOOLCHANGE START") != std::string::npos) {
            pending.change_follows = true;
            return;
        }
        if (raw.rfind("; TOOLCHANGE_MARK", 0) == 0) {
            if (is_pending && confirmed)
                crossings.push_back(pending);
            is_pending = confirmed = false;
            return;
        }
        char event = 0;
        double e = 0.;
        if (line.cmd_is("G10")) {
            event = 'r';
            e     = -1.;
        } else if (line.cmd_is("G11")) {
            event = 'u';
            e     = 1.;
        } else if (!line.cmd_is("G0") && !line.cmd_is("G1") && !line.cmd_is("G2") && !line.cmd_is("G3"))
            return;
        else if (line.dist_X(self) != 0.f || line.dist_Y(self) != 0.f) {
            if (is_pending && confirmed) {
                pending.return_z       = self.z() - pending.tower_z;
                pending.feedrate_after = self.f();
                crossings.push_back(pending);
            }
            is_pending = confirmed = false;
            const Vec2d from(double(self.x()), double(self.y()));
            const Vec2d to(double(line.has_x() ? line.x() : self.x()), double(line.has_y() ? line.y() : self.y()));
            if (in_tower && !line.has_e() && raw.find(';') == std::string::npos && on_tower(from.x(), from.y()) && on_tower(to.x(), to.y())) {
                pending            = TowerCrossing();
                pending.length     = (to - from).norm();
                pending.before     = events;
                pending.retracted  = retracted;
                pending.lift       = self.z() - xy_z;
                pending.layer_z    = layer_z;
                pending.tower_z    = xy_z;
                is_pending         = true;
            }
            events.clear();
            retracted = 0.;
            xy_z      = self.z();
            return;
        } else if (line.has_e()) {
            e     = line.dist_E(self);
            event = e < 0. ? 'r' : 'u';
        } else if (line.dist_Z(self) != 0.f)
            event = line.dist_Z(self) > 0.f ? 'l' : 'd';
        else if (line.has_f() && is_pending)
            pending.resets_feedrate = true;
        if (event == 0)
            return;
        events += event;
        if (e < 0.)
            retracted -= e;
        if (is_pending) {
            pending.after += event;
            if (e > 0.)
                pending.unretracted += e;
        }
    });
    return crossings;
}

// Crossings shorter than the 2 mm retraction_minimum_travel are travels the filament keeps primed for.
static constexpr double crossing_min_travel = 2.;

static bool retracts_for(const TowerCrossing &crossing) { return crossing.length > crossing_min_travel + 0.01; }

TEST_CASE("A Type 2 tower retracts and lifts for its travel from the tool change to the layer finish", "[WipeTower][Regression]")
{
    const bool semm     = GENERATE(false, true);
    const bool firmware = GENERATE(false, true);
    INFO((semm ? "single extruder MMU" : "toolchanger") << (firmware ? ", firmware retraction" : ""));
    DynamicPrintConfig config = two_changes_per_layer_config(semm);
    if (firmware)
        // Firmware retraction retracts for a travel even with a retraction length of 0.
        config.set_deserialize_strict({ { "use_firmware_retraction", "1" }, { "retraction_length", "0" } });
    const auto [out, footprint]                 = slice_with_tower_footprint({ make_cube(10., 10., 10.) }, config);
    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    REQUIRE(std::count_if(crossings.begin(), crossings.end(), retracts_for) > 10);
    for (const TowerCrossing &crossing : crossings) {
        INFO("crossing of " << crossing.length << " mm, before: " << crossing.before << ", after: " << crossing.after);
        CHECK_FALSE(crossing.change_follows);
        if (crossing.length > crossing_min_travel - 0.01 && !retracts_for(crossing))
            continue; // on the threshold
        if (!retracts_for(crossing)) {
            CHECK(crossing.before.empty());
            CHECK(crossing.after.empty());
            continue;
        }
        // Retract, lift, cross, lower, unretract, and the tower carries on at its own feedrate and Z.
        CHECK(crossing.before == "rl");
        CHECK(crossing.after == "du");
        CHECK_THAT(crossing.lift, Catch::Matchers::WithinAbs(0.4, 1e-3));
        CHECK_THAT(crossing.return_z, Catch::Matchers::WithinAbs(0., 1e-3));
        CHECK_THAT(crossing.unretracted, Catch::Matchers::WithinAbs(crossing.retracted, 1e-4));
        CHECK_THAT(crossing.feedrate_after, Catch::Matchers::WithinAbs(7200., 1e-3));
    }
}

TEST_CASE("A Type 2 tower retracts and lifts for its travel from the layer finish to a tool change", "[WipeTower][Regression]")
{
    const auto [semm, ramming] = GENERATE(table<bool, bool>({ { false, false }, { false, true }, { true, true } }));
    INFO((semm ? "single extruder MMU" : "toolchanger") << (ramming ? ", ramming" : ""));
    // Filament 2 counts as soluble on the tower, so a layer that changes to it finishes the tower first.
    DynamicPrintConfig config = tower_arrival_config(semm, ramming);
    config.set_deserialize_strict({ { "wipe_tower_filament", "1" } });
    const auto [out, footprint]                 = slice_with_tower_footprint({ make_cube(10., 10., 10.) }, config);
    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    size_t                           checked   = 0;
    for (const TowerCrossing &crossing : crossings) {
        if (!crossing.change_follows || !retracts_for(crossing))
            continue;
        ++checked;
        INFO("crossing of " << crossing.length << " mm, before: " << crossing.before << ", after: " << crossing.after);
        CHECK(crossing.before == "rl");
        REQUIRE_FALSE(crossing.after.empty());
        CHECK(crossing.after.front() == 'd');
        if (ramming) {
            // The ram starts primed, at the tower Z.
            CHECK(crossing.after == "du");
            CHECK_THAT(crossing.return_z, Catch::Matchers::WithinAbs(0., 1e-3));
        } else
            // The change retracts the filament further: priming it in between would leave a blob.
            CHECK(crossing.after.find('u') == std::string::npos);
    }
    CHECK(checked > 5);
    if (!semm && !ramming)
        // The change retracts only what the crossing left, and the next tool change of that tool primes all of it.
        CHECK(first_unbalanced_retraction(out, 10., true) == "");
}

TEST_CASE("A Type 2 tower crosses itself primed when the filament does not retract for the travel", "[WipeTower][Regression]")
{
    const auto [key, value] = GENERATE(table<std::string, std::string>({ { "retraction_length", "0" },
                                                                         { "retraction_minimum_travel", "1000" } }));
    INFO(key << " " << value);
    DynamicPrintConfig config = two_changes_per_layer_config(false);
    config.set_deserialize_strict({ { key, value } });
    const auto [out, footprint]                 = slice_with_tower_footprint({ make_cube(10., 10., 10.) }, config);
    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    REQUIRE(std::count_if(crossings.begin(), crossings.end(), retracts_for) > 10);
    for (const TowerCrossing &crossing : crossings) {
        INFO("crossing of " << crossing.length << " mm, before: " << crossing.before << ", after: " << crossing.after);
        CHECK(crossing.before.empty());
        CHECK(crossing.after.empty());
        CHECK_THAT(crossing.lift, Catch::Matchers::WithinAbs(0., 1e-3));
        CHECK_FALSE(crossing.resets_feedrate);
    }
}

TEST_CASE("A Type 2 tower retracts without a lift for its crossing travel when Z hop is off", "[WipeTower][Regression]")
{
    DynamicPrintConfig config = two_changes_per_layer_config(false);
    config.set_deserialize_strict({ { "z_hop", "0" } });
    const auto [out, footprint]                 = slice_with_tower_footprint({ make_cube(10., 10., 10.) }, config);
    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    REQUIRE(std::count_if(crossings.begin(), crossings.end(), retracts_for) > 10);
    for (const TowerCrossing &crossing : crossings) {
        if (!retracts_for(crossing))
            continue;
        INFO("crossing of " << crossing.length << " mm, before: " << crossing.before << ", after: " << crossing.after);
        CHECK(crossing.before == "r");
        CHECK(crossing.after == "u");
        CHECK_THAT(crossing.lift, Catch::Matchers::WithinAbs(0., 1e-3));
    }
}

TEST_CASE("Without sparse layers a Type 2 tower lifts for its crossing travel from the tower's own Z", "[WipeTower][Regression]")
{
    // As in the upstream no-sparse-layers cases: filament 2 on top surfaces only, so the layers between the short
    // cube's top and the tall cube's top have no tool change and the tower skips them: at the tall cube's top it is
    // still about 2 mm high.
    // Edge: with two filaments each of those top layers changes the tool once (the layer starts with the filament
    // the last one ended with), and a layer finish joined to the only change of its layer starts where that purge
    // ended, so the upstream case is not required to reach a long crossing below the layer here; it keeps its checks
    // of the crossings it has. The section that must reach the case irons the tall cube's top with a third
    // filament: its top layer then changes the tool twice, on the tower about 8 mm below.
    const bool ironing = GENERATE(false, true);
    INFO((ironing ? "three filaments, the top ironed with the third" : "two filaments, as upstream"));
    DynamicPrintConfig config = crossing_multifilament_config(ironing ? 3 : 2, {
        { "top_surface_filament",           "2"     },
        { "enable_prime_tower",             "1"     },
        { "wipe_tower_type",                "type2" },
        { "wipe_tower_no_sparse_layers",    "1"     },
        { "wipe_tower_x",                   "30"    },
        { "wipe_tower_y",                   "30"    },
        { "layer_height",                   "0.2"   },
        { "single_extruder_multi_material", "0"     },
        { "nozzle_diameter",                ironing ? "0.4,0.4,0.4" : "0.4,0.4" },
        { "filament_multitool_ramming",     ironing ? "1,1,1" : "1,1" },
        { "gcode_comments",                 "1"     },
        { "timelapse_type",                 "0"     },
        { "raft_layers",                    "0"     } });
    if (ironing)
        config.set_deserialize_strict({ { "ironing_type", "topmost" }, { "ironing_filament", "3" } });
    TriangleMesh tall = make_cube(10., 10., 10.);
    tall.translate(120.f, 120.f, 0.f);
    TriangleMesh low = make_cube(10., 10., 2.);
    low.translate(150.f, 120.f, 0.f);
    std::vector<TriangleMesh> meshes;
    meshes.emplace_back(std::move(tall));
    meshes.emplace_back(std::move(low));
    const auto [out, footprint]                 = slice_with_tower_footprint(std::move(meshes), config, false);
    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    size_t retracting = 0, below = 0;
    double longest = 0., lowest_tower = 1e9, highest_layer = 0.;
    for (const TowerCrossing &crossing : crossings) {
        longest = std::max(longest, crossing.length);
        if (!retracts_for(crossing))
            continue;
        ++retracting;
        lowest_tower  = std::min(lowest_tower, crossing.tower_z);
        highest_layer = std::max(highest_layer, crossing.layer_z);
        INFO("crossing of " << crossing.length << " mm at tower Z " << crossing.tower_z << ", layer Z " << crossing.layer_z);
        if (crossing.tower_z < crossing.layer_z - 0.1)
            ++below;
        CHECK(crossing.before == "rl");
        CHECK(crossing.after == "du");
        CHECK_THAT(crossing.lift, Catch::Matchers::WithinAbs(0.4, 1e-3));
        CHECK_THAT(crossing.return_z, Catch::Matchers::WithinAbs(0., 1e-3));
    }
    CAPTURE(crossings.size(), retracting, below, longest, lowest_tower, highest_layer);
    if (ironing) {
        // Ordered, so a failure says which part is missing: crossings at all, long ones, long ones below the layer.
        REQUIRE(crossings.size() > 0);
        REQUIRE(retracting > 0);
        CHECK(below > 0);
    }
}

// X, Y, Z and E of every extruding move.
static std::vector<std::array<double, 4>> extruding_moves(const std::string &gcode)
{
    std::vector<std::array<double, 4>> moves;
    GCodeReader                        parser;
    parser.parse_buffer(gcode, [&moves](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.extruding(self) && (line.has_x() || line.has_y()))
            moves.push_back({ line.has_x() ? line.x() : self.x(), line.has_y() ? line.y() : self.y(), self.z(), line.dist_E(self) });
    });
    return moves;
}

TEST_CASE("Retracting for the Type 2 tower's crossing travel leaves every extrusion as it was", "[WipeTower][Regression]")
{
    // Without a retraction length nothing retracts for the crossing, which leaves the G-code as it was
    // before the crossing retracted, apart from the retractions of the other travels.
    const bool semm = GENERATE(false, true);
    INFO((semm ? "single extruder MMU" : "toolchanger"));
    const DynamicPrintConfig config = two_changes_per_layer_config(semm);
    DynamicPrintConfig       no_retraction = config;
    no_retraction.set_deserialize_strict({ { "retraction_length", "0" } });
    const std::vector<std::array<double, 4>> retracting = extruding_moves(slice_with_tower_footprint({ make_cube(10., 10., 10.) }, config).first);
    const std::vector<std::array<double, 4>> primed     = extruding_moves(slice_with_tower_footprint({ make_cube(10., 10., 10.) }, no_retraction).first);
    REQUIRE_FALSE(retracting.empty());
    REQUIRE(retracting.size() == primed.size());
    for (size_t i = 0; i < retracting.size(); ++i) {
        CAPTURE(i);
        for (size_t axis = 0; axis < 3; ++axis)
            CHECK_THAT(retracting[i][axis], Catch::Matchers::WithinAbs(primed[i][axis], 1e-3));
        CHECK_THAT(retracting[i][3], Catch::Matchers::WithinAbs(primed[i][3], 1e-4));
    }
}

// Edge: the banded Type 2 tower (wipe_tower_material_blocks, on in the U1 processes) with two filament categories.
// A banded result can be joined twice: a band fill behind its change and a finish (or the start filament's band
// fill) in front of it, so it can carry a crossing on each side of the change. A U1-like toolchanger (one nozzle per
// tool, 0.8 mm retraction, 0.4 mm Z hop), with or without its ramming; every layer has three or four filaments,
// so two or three changes, and the crossing travel retracts from 1 mm on.
static DynamicPrintConfig banded_crossing_config(unsigned int tools, bool ramming)
{
    const std::string types[] = { "PLA", "PETG", "PLA", "PETG" };
    std::string       filament_types, nozzles, ram;
    for (unsigned int i = 0; i < tools; ++i) {
        filament_types += (i ? ";" : "") + types[i % 4];
        nozzles += (i ? "," : "") + std::string("0.4");
        ram += (i ? "," : "") + std::string(ramming ? "1" : "0");
    }
    DynamicPrintConfig config = crossing_multifilament_config(tools, {
        { "sparse_infill_filament",            "1"      },
        { "solid_infill_filament",             tools > 3 ? "4" : "1" },
        { "top_surface_filament",              "1"      },
        { "bottom_surface_filament",           "1"      },
        { "wall_filament",                     "2"      },
        { "outer_wall_filament",               "3"      },
        { "enable_prime_tower",                "1"      },
        { "wipe_tower_type",                   "type2"  },
        { "wipe_tower_material_blocks",        "1"      },
        { "wipe_tower_x",                      "50"     },
        { "wipe_tower_y",                      "50"     },
        { "layer_height",                      "0.2"    },
        { "gcode_flavor",                      "klipper" },
        { "single_extruder_multi_material",    "0"      },
        { "enable_filament_ramming",           "0"      },
        { "nozzle_diameter",                   nozzles  },
        { "filament_multitool_ramming",        ram      },
        { "filament_multitool_ramming_volume", "10"     },
        { "filament_multitool_ramming_flow",   "10"     },
        { "retraction_length",                 "0.8"    },
        { "retraction_minimum_travel",         "1"      },
        { "z_hop",                             "0.4"    },
        { "change_filament_gcode",             toolchange_mark },
        { "gcode_comments",                    "1"      } });
    config.set_deserialize_strict({ { "filament_type", filament_types } });
    return config;
}

// Whether `out` (sliced from a 10 x 10 x 6 mm cube under `config`) has a banded tower. A change that rams marks its
// split purge ("; CP TOOLCHANGE MATERIAL BAND"); without a ram no change is split, so compare with the key off.
static bool banded_tower_laid(const DynamicPrintConfig &config, const std::string &out)
{
    if (out.find("; CP TOOLCHANGE MATERIAL BAND") != std::string::npos)
        return true;
    DynamicPrintConfig unbanded = config;
    unbanded.set_deserialize_strict({ { "wipe_tower_material_blocks", "0" } });
    return extruding_moves(slice_with_tower_footprint({ make_cube(10., 10., 6.) }, unbanded).first) != extruding_moves(out);
}

TEST_CASE("A banded Type 2 tower retracts each crossing with the filament loaded there", "[WipeTower][Regression][Blocks]")
{
    const unsigned int tools   = GENERATE(3u, 4u);
    const bool         ramming = GENERATE(false, true);
    INFO(tools << " tools" << (ramming ? ", ramming" : ", no ramming"));
    const DynamicPrintConfig config     = banded_crossing_config(tools, ramming);
    const auto [out, footprint]          = slice_with_tower_footprint({ make_cube(10., 10., 6.) }, config);
    REQUIRE(banded_tower_laid(config, out));
    CHECK(out.find("[wipe_tower_crossing") == std::string::npos); // every placeholder filled

    const std::vector<TowerCrossing> crossings = tower_crossings(out, footprint);
    constexpr double min_travel = 1.;
    size_t           before_change = 0, after_change = 0, shell_entries = 0;
    for (const TowerCrossing &crossing : crossings) {
        INFO("crossing of " << crossing.length << " mm at layer Z " << crossing.layer_z << ", before: " << crossing.before
                            << ", after: " << crossing.after << (crossing.change_follows ? ", a change follows" : ""));
        // The way into a shell laid in front of the first change (D7 review F1): the tower's own retraction, without
        // a lift, whatever the length. Not this travel. A change that does not ram then retracts its filament (the
        // events after it are taken up to the change G-code).
        const bool shell_entry = crossing.before == "r" && std::abs(crossing.lift) < 1e-3 && !crossing.after.empty() &&
                                 crossing.after.front() == 'u' &&
                                 (crossing.after.size() == 1 ||
                                  (crossing.change_follows && !ramming && crossing.after.find('u', 1) == std::string::npos));
        if (shell_entry) {
            ++shell_entries;
            CHECK_THAT(crossing.unretracted, Catch::Matchers::WithinAbs(crossing.retracted, 1e-4));
            continue;
        }
        if (crossing.length < min_travel + 0.01) {
            if (crossing.length > min_travel - 0.01)
                continue; // on the threshold
            CHECK(crossing.before.empty());
            CHECK(crossing.after.empty());
            continue;
        }
        // Retract and lift, cross, lower.
        CHECK(crossing.before == "rl");
        CHECK_THAT(crossing.lift, Catch::Matchers::WithinAbs(0.4, 1e-3));
        REQUIRE_FALSE(crossing.after.empty());
        CHECK(crossing.after.front() == 'd');
        if (crossing.change_follows) {
            ++before_change;
            if (!ramming) {
                // The change retracts the old filament further: priming it in between would leave a blob.
                CHECK(crossing.after.find('u') == std::string::npos);
                continue;
            }
        } else
            ++after_change;
        // Then un-retract what was retracted, with the filament that crossed, and go on at the tower's Z.
        CHECK(crossing.after == "du");
        CHECK_THAT(crossing.unretracted, Catch::Matchers::WithinAbs(crossing.retracted, 1e-4));
        CHECK_THAT(crossing.return_z, Catch::Matchers::WithinAbs(0., 1e-3));
    }
    CAPTURE(crossings.size(), before_change, after_change, shell_entries);
    CHECK(after_change > 0);
    CHECK(before_change > 0);
    // Each tool's filament is back where it was at its next extrusion: nothing extrudes retracted, nothing is primed
    // past its retraction, over the tool changes too.
    CHECK(first_unbalanced_retraction(out, 10., true) == "");
}

TEST_CASE("Retracting for a banded Type 2 tower's crossings leaves every extrusion as it was", "[WipeTower][Regression][Blocks]")
{
    // With a travel threshold no crossing reaches, the tower crosses primed, as it did before; the other travels
    // lose their retractions too, which moves no extrusion.
    const unsigned int tools   = GENERATE(3u, 4u);
    const bool         ramming = GENERATE(false, true);
    INFO(tools << " tools" << (ramming ? ", ramming" : ", no ramming"));
    const DynamicPrintConfig config  = banded_crossing_config(tools, ramming);
    DynamicPrintConfig       primed_config = config;
    primed_config.set_deserialize_strict({ { "retraction_minimum_travel", "1000" } });
    const std::string retracting_out = slice_with_tower_footprint({ make_cube(10., 10., 6.) }, config).first;
    const std::string primed_out     = slice_with_tower_footprint({ make_cube(10., 10., 6.) }, primed_config).first;
    REQUIRE(banded_tower_laid(config, retracting_out));
    REQUIRE(banded_tower_laid(primed_config, primed_out));
    const std::vector<std::array<double, 4>> retracting = extruding_moves(retracting_out);
    const std::vector<std::array<double, 4>> primed     = extruding_moves(primed_out);
    REQUIRE_FALSE(retracting.empty());
    REQUIRE(retracting.size() == primed.size());
    for (size_t i = 0; i < retracting.size(); ++i) {
        CAPTURE(i);
        for (size_t axis = 0; axis < 3; ++axis)
            CHECK_THAT(retracting[i][axis], Catch::Matchers::WithinAbs(primed[i][axis], 1e-3));
        CHECK_THAT(retracting[i][3], Catch::Matchers::WithinAbs(primed[i][3], 1e-4));
    }
}

// ---------------------------------------------------------------------------------------------------
// The speed set on the printer's screen (M220) and the heater across a tower change.

static size_t count_lines(const std::vector<std::string> &lines, const std::string &command)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [&command](const std::string &line) {
        return line.rfind(command, 0) == 0 && (line.size() == command.size() || line[command.size()] == ' ');
    }));
}

TEST_CASE("The tower only changes the speed override where the printer can restore it", "[WipeTower][Regression]")
{
    SECTION("no backup on the printer: the override is left alone") {
        const std::string flavor     = GENERATE(as<std::string>{}, "klipper", "reprapfirmware");
        const std::string tower_type = GENERATE(as<std::string>{}, "type1", "type2");
        CAPTURE(flavor, tower_type);
        DynamicPrintConfig config = two_filament_tower_config(flavor, false);
        config.set_deserialize_strict({ { "wipe_tower_type", tower_type } });
        const std::vector<std::string> lines = split_lines(slice_two_filament_tower(config));
        CHECK(count_lines(lines, "; CP TOOLCHANGE START") > 10);
        CHECK(std::none_of(lines.begin(), lines.end(), [](const std::string &line) { return line.rfind("M220", 0) == 0; }));
    }
    SECTION("Marlin and the U1: backed up, set and restored at every change") {
        const std::string flavor = GENERATE(as<std::string>{}, "marlin", "marlin2", "klipper");
        CAPTURE(flavor);
        DynamicPrintConfig config = two_filament_tower_config(flavor, flavor == "klipper");
        config.set_deserialize_strict({ { "wipe_tower_type", "type2" } });
        const std::vector<std::string> lines = split_lines(slice_two_filament_tower(config));
        const size_t set = count_lines(lines, "M220 S100");
        CHECK(set > 10);
        CHECK(count_lines(lines, "M220 B") == set);
        CHECK(count_lines(lines, "M220 R") == set);
    }
}

TEST_CASE("The tower keeps the first layer temperature of a filament with none for the other layers", "[WipeTower][Regression]")
{
    SECTION("after a tower interface") {
        const std::string tower_type = GENERATE(as<std::string>{}, "type1", "type2");
        const std::string cool_early = GENERATE(as<std::string>{}, "0", "1");
        CAPTURE(tower_type, cool_early);
        DynamicPrintConfig config = two_filament_tower_config("klipper", false);
        config.set_deserialize_strict({
            { "wipe_tower_type", tower_type },
            { "wipe_tower_interface_temp", "1" },
            { "wipe_tower_interface_trigger", "every_toolchange" },
            { "enable_tower_interface_cooldown_during_tower", cool_early },
            { "filament_tower_interface_print_temp", "250,250" },
            { "nozzle_temperature_initial_layer", "215,225" },
            { "nozzle_temperature", "0,0" },
        });
        std::map<int, size_t> temperatures;
        for (const std::string &line : split_lines(wipe_tower_regions(slice_two_filament_tower(config))))
            if (const int t = temp_of(line); t >= 0)
                ++temperatures[t];
        CHECK(temperatures[250] > 10);
        CHECK(temperatures[215] > 10);
        CHECK(temperatures[225] > 10);
        CHECK(temperatures[0] == 0);
    }
    SECTION("at a change on a single nozzle") {
        DynamicPrintConfig config = two_filament_tower_config("klipper", false);
        config.set_deserialize_strict({
            { "wipe_tower_type", "type2" },
            { "single_extruder_multi_material", "1" },
            { "nozzle_temperature_initial_layer", "200,240" },
            { "nozzle_temperature", "0,240" },
        });
        std::map<int, size_t> temperatures;
        for (const std::string &line : split_lines(wipe_tower_regions(slice_two_filament_tower(config))))
            if (const int t = temp_of(line); t >= 0)
                ++temperatures[t];
        CHECK(temperatures[240] > 10);
        CHECK(temperatures[200] > 10);
        CHECK(temperatures[0] == 0);
    }
}
