#include <catch2/catch.hpp>

#include <cctype>
#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <vector>
#include <algorithm>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

#include "libslic3r/GCode.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/calib.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "test_data.hpp"

#include <cmath>

using namespace Slic3r;
using namespace Slic3r::Test;

SCENARIO("Origin manipulation", "[GCode]") {
	Slic3r::GCode gcodegen;
	WHEN("set_origin to (10,0)") {
    	gcodegen.set_origin(Vec2d(10,0));
    	REQUIRE(gcodegen.origin() == Vec2d(10, 0));
    }
	WHEN("set_origin to (10,0) and translate by (5, 5)") {
		gcodegen.set_origin(Vec2d(10,0));
		gcodegen.set_origin(gcodegen.origin() + Vec2d(5, 5));
		THEN("origin returns reference to point") {
    		REQUIRE(gcodegen.origin() == Vec2d(15,5));
    	}
    }
}

// Orca #15755 (selective): U1 end-G-code metadata from the sliced per-filament flow type.
static std::string slice_volume_type_end_gcode(const std::vector<int> &filament_vts,
                                               const std::vector<int> &nozzle_vts = {})
{
    DynamicPrintConfig config    = DynamicPrintConfig::full_print_config();
    const unsigned     n         = unsigned(std::max<size_t>(filament_vts.size(), 2));
    const unsigned     extruders = unsigned(std::max<size_t>(nozzle_vts.size(), 2));
    config.set_num_extruders(extruders);
    config.set_num_filaments(n);
    // GCode.cpp sizes filament_volume_type_list by physical filament_type (not
    // MixedFilamentManager virtual IDs). set_num_filaments() does not resize
    // filament_type, so pin it to the physical count the helper is testing.
    {
        auto *ft = config.option<ConfigOptionStrings>("filament_type", true);
        REQUIRE(ft != nullptr);
        ft->values.assign(n, std::string("PLA"));
    }
    config.set_deserialize_strict({
        { "machine_end_gcode",              "; TEST_FVT = {filament_volume_type_list}" },
        { "machine_start_gcode",            "" },
        { "single_extruder_multi_material", "0" },
        { "layer_height",                   "0.2" },
        { "initial_layer_print_height",     "0.2" },
    });
    if (!filament_vts.empty()) {
        auto *fvt = config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true);
        REQUIRE(fvt != nullptr);
        fvt->values = filament_vts;
    }
    if (!nozzle_vts.empty()) {
        auto *nvt = config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true);
        REQUIRE(nvt != nullptr);
        nvt->values = nozzle_vts;
    }

    TriangleMesh a = mesh(TestMesh::cube_20x20x20);
    TriangleMesh b = mesh(TestMesh::cube_20x20x20);
    b.translate(30.f, 0.f, 0.f);
    return slice({ a, b }, config);
}

TEST_CASE("filament_volume_type_list is emitted in end G-code from filament_volume_type", "[GCode][U1]")
{
    SECTION("mixed Standard / High Flow") {
        const std::string gcode = slice_volume_type_end_gcode({ int(fvtStandard), int(fvtHighFlow) });
        REQUIRE(gcode.find("; TEST_FVT = standard,high_flow\n") != std::string::npos);
    }
    SECTION("defaults are standard,standard") {
        const std::string gcode = slice_volume_type_end_gcode({});
        REQUIRE(gcode.find("; TEST_FVT = standard,standard\n") != std::string::npos);
    }
    SECTION("nozzle high_flow does not override filament standard") {
        const std::string gcode = slice_volume_type_end_gcode({ int(fvtStandard), int(fvtStandard) },
                                                             { int(nvtStandard), int(nvtHighFlow) });
        REQUIRE(gcode.find("; TEST_FVT = standard,standard\n") != std::string::npos);
    }
    SECTION("extra filaments follow filament_volume_type") {
        const std::string gcode = slice_volume_type_end_gcode({ int(fvtStandard), int(fvtHighFlow), int(fvtStandard) });
        REQUIRE(gcode.find("; TEST_FVT = standard,high_flow,standard\n") != std::string::npos);
    }
}

// Some firmwares only scan the last N lines of the file for "estimated printing time", so it
// must stay close to EOF regardless of the resolved-settings config block's size.
TEST_CASE("Estimated printing time comment follows the config block", "[GCode]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const std::string  gcode  = slice({TestMesh::cube_20x20x20}, config);
    const size_t       config_block_end = gcode.find("; CONFIG_BLOCK_END");
    const size_t       time_comment     = gcode.rfind("; estimated printing time");
    REQUIRE(config_block_end != std::string::npos);
    REQUIRE(time_comment != std::string::npos);
    REQUIRE(time_comment > config_block_end);
}

// FanMover (active when fan_speedup_time or fan_kickstart != 0) can split a G1 to insert an
// early fan command. GCode::set_extruder must bracket change_filament_gcode so those travels
// stay intact. FanMover keys off a "; custom gcode" prefix and ignores comments shorter than
// 17 chars, so the start marker is "; custom gcode start".
TEST_CASE("Toolchange custom gcode is not split by FanMover", "[GCode][FanMover]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.set_key_value("change_filament_gcode", new ConfigOptionString("G1 X10 F5000\nG1 X70 F5000"));
    config.set_deserialize_strict({
        {"skirt_loops",           0},
        {"brim_type",             "no_brim"},
        {"print_sequence",        "by object"},
        {"fan_speedup_time",      0.5},
        {"fan_kickstart",         0.5},
        {"fan_speedup_overhangs", 0},
        {"machine_start_gcode",   ""},
    });
    config.option<ConfigOptionInts>("close_fan_the_first_x_layers")->values = {0, 0};
    config.option<ConfigOptionFloats>("fan_min_speed")->values              = {50., 50.};

    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[1]->volumes.front()->config.set("extruder", 2);
    print.apply(model, config);

    const std::string gcode = Test::gcode(print);

    const size_t start = gcode.find("; custom gcode start");
    REQUIRE(start != std::string::npos);
    const size_t end = gcode.find("; custom gcode end", start);
    REQUIRE(end != std::string::npos);
    CHECK(gcode.substr(start, end - start).find("G1 X10 F5000\nG1 X70 F5000") != std::string::npos);
}

// Orca #15904 Type1 delta: WipeTowerIntegration::append_tcr must bracket change_filament_gcode
// the same way set_extruder already does (#170). Type1 is the Bambu planner (is_BBL_printer).
// ;_FORCE_RESUME_FAN_SPEED, the retract prefix and the #15441 Z-restore stay outside the span.
TEST_CASE("Type1 wipe-tower toolchange custom gcode is not split by FanMover", "[GCode][FanMover][WipeTower]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values                = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values                = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.set_key_value("change_filament_gcode", new ConfigOptionString("G1 X10 F5000\nG1 X70 F5000"));
    config.set_deserialize_strict({
        {"skirt_loops",                0},
        {"brim_type",                  "no_brim"},
        {"fan_speedup_time",           0.5},
        {"fan_kickstart",              0.5},
        {"fan_speedup_overhangs",      0},
        {"machine_start_gcode",        ""},
        {"wipe_tower_wall_type",       "rectangle"},
        {"layer_height",               "0.2"},
        {"initial_layer_print_height", "0.2"},
    });
    config.option<ConfigOptionInts>("close_fan_the_first_x_layers")->values = {0, 0};
    config.option<ConfigOptionFloats>("fan_min_speed")->values              = {50., 50.};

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
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.set_status_silent();
    REQUIRE(print.has_wipe_tower());

    const std::string gcode = Test::gcode(print);
    REQUIRE(gcode.find("CP TOOLCHANGE") != std::string::npos);

    const size_t start = gcode.find("; custom gcode start");
    REQUIRE(start != std::string::npos);
    const size_t end = gcode.find("; custom gcode end", start);
    REQUIRE(end != std::string::npos);
    const std::string span = gcode.substr(start, end - start);
    CHECK(span.find("G1 X10 F5000\nG1 X70 F5000") != std::string::npos);
    CHECK(span.find(";_FORCE_RESUME_FAN_SPEED") == std::string::npos);
    const size_t resume = gcode.find(";_FORCE_RESUME_FAN_SPEED", end);
    REQUIRE(resume != std::string::npos);
}

TEST_CASE("Klipper object labels name each copy without the characters Klipper cannot parse", "[GCode]")
{
    const std::pair<const char *, const char *> cases[] = {
        {"my part (2)", "my_part_2"},
        {"(cube)",      "cube"},
    };
    for (const auto &[name, label] : cases) {
        DYNAMIC_SECTION(name) {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_deserialize_strict({
                {"gcode_flavor",   "klipper"},
                {"exclude_object", "1"},
                {"printable_area", "0x0,400x0,400x400,0x400"},
            });
            Print print;
            Model model;
            init_print({TestMesh::cube_20x20x20}, print, model, config);
            REQUIRE(model.objects.size() == 1);
            model.objects.front()->name = name;
            model.objects.front()->add_instance()->set_offset(Vec3d(40., 0., 0.));
            print.apply(model, config);

            const std::string gcode = Test::gcode(print);
            for (const char *copy : {"0", "1"}) {
                const std::string instance_label = std::string(label) + "_id_0_copy_" + copy;
                INFO(instance_label);
                CHECK(gcode.find("EXCLUDE_OBJECT_DEFINE NAME=" + instance_label + " ") != std::string::npos);
                CHECK(gcode.find("EXCLUDE_OBJECT_START NAME=" + instance_label + "\n") != std::string::npos);
            }
        }
    }
}

TEST_CASE("The pressure advance pattern defines its objects with the flavor's own command", "[GCode]")
{
    const std::string flavor  = GENERATE(as<std::string>{}, "klipper", "marlin", "marlin2", "reprapfirmware");
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"gcode_flavor", flavor}, {"exclude_object", "1"},
                                   {"machine_start_gcode", ";PRINT_AREA {first_layer_print_min[0]},{first_layer_print_min[1]} "
                                                           "{first_layer_print_max[0]},{first_layer_print_max[1]}"}});
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 1);
    model.objects.front()->add_instance()->set_offset(Vec3d(40., 0., 0.));
    print.apply(model, config);
    Calib_Params params;
    params.mode = CalibMode::Calib_PA_Pattern;
    print.set_calib_params(params);

    const std::string gcode = Test::gcode(print);
    const size_t      end   = gcode.find("; EXECUTABLE_BLOCK_END");
    REQUIRE(end != std::string::npos);
    const std::string executable_block = gcode.substr(0, end);

    size_t                             klipper_defines = 0, named_objects = 0;
    std::string                        longest_m486;
    std::map<std::string, std::string> define_lines_by_name;
    std::set<std::string>              started_names, ended_names;
    std::istringstream                 lines(executable_block);
    for (std::string line; std::getline(lines, line);) {
        // The start and stop markers write nothing after the name.
        const auto rest_after = [&line](std::string_view prefix) -> std::optional<std::string> {
            if (line.compare(0, prefix.size(), prefix) != 0)
                return std::nullopt;
            return line.substr(prefix.size());
        };
        if (const auto defined = rest_after("EXCLUDE_OBJECT_DEFINE NAME=")) {
            define_lines_by_name.emplace(defined->substr(0, defined->find(' ')), line);
            ++klipper_defines;
        } else if (const auto started = rest_after("EXCLUDE_OBJECT_START NAME=")) {
            started_names.insert(*started);
        } else if (const auto ended = rest_after("EXCLUDE_OBJECT_END NAME=")) {
            ended_names.insert(*ended);
        } else if (line.rfind("M486", 0) == 0) {
            // The start and stop markers write only M486 S.
            if (line.find(" A") != std::string::npos)
                ++named_objects;
            if (line.size() > longest_m486.size())
                longest_m486 = line;
        }
    }

    struct Label
    {
        std::string name, id;
    };
    std::vector<Label> labels;
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &inst : object->instances())
            labels.push_back({get_instance_name(object, inst.id), std::to_string(inst.unique_id)});
    REQUIRE(labels.size() == 2);

    CAPTURE(flavor);
    if (flavor == "klipper") {
        const auto join = [](const std::set<std::string> &names) {
            std::string joined;
            for (const std::string &name : names)
                joined += (joined.empty() ? "" : ", ") + name;
            return joined;
        };
        std::set<std::string> expected, defined_names;
        for (const Label &label : labels)
            expected.insert(label.name);
        for (const auto &define : define_lines_by_name)
            defined_names.insert(define.first);
        // Klipper keys the definition, the start and the stop on one name, so a definition no marker
        // uses cancels nothing.
        CAPTURE(join(expected), join(defined_names), join(started_names), join(ended_names));
        CHECK(defined_names == expected);
        CHECK(started_names == expected);
        CHECK(ended_names == expected);
        // Catches a name defined twice, which Klipper lists twice and the set above collapses.
        CHECK(klipper_defines == labels.size());
        CHECK(executable_block.find("Orca-PA-Calibration-Test") == std::string::npos);
        // Klipper registers an object from its start marker on its own, so a definition adds
        // something only when it comes first and has an outline.
        CHECK(executable_block.find("EXCLUDE_OBJECT_DEFINE") < executable_block.find("EXCLUDE_OBJECT_START"));
        const auto bounds_after = [](const std::string &text, const std::string &key) {
            BoundingBoxf bounds;
            const size_t at = text.find(key);
            if (at == std::string::npos)
                return bounds;
            const std::string points = text.substr(at, text.find('\n', at) - at);
            const std::regex  point(R"((-?[\d.]+),(-?[\d.]+))");
            for (std::sregex_iterator it(points.begin(), points.end(), point), last; it != last; ++it)
                bounds.merge(Vec2d(std::stod((*it)[1]), std::stod((*it)[2])));
            return bounds;
        };
        const BoundingBoxf print_area = bounds_after(executable_block, ";PRINT_AREA ");
        REQUIRE(print_area.defined);
        for (const auto &define : define_lines_by_name) {
            const std::string &definition = define.second;
            CAPTURE(definition);
            CHECK(definition.find(" CENTER=") != std::string::npos);
            // Adaptive bed mesh and purge macros read the outlines to find where the print is.
            const BoundingBoxf outline = bounds_after(definition, " POLYGON=");
            CHECK(outline.defined);
            CHECK(outline.contains(print_area.min));
            CHECK(outline.contains(print_area.max));
        }
        CHECK(executable_block.find("M486") == std::string::npos);
    } else {
        CHECK(executable_block.find("EXCLUDE_OBJECT") == std::string::npos);
        for (const Label &label : labels) {
            const std::string define = flavor == "reprapfirmware" ? "M486 S" + label.id + " A\"" + label.name + "\""
                                                                  : "M486 S" + label.id + "\nM486 A" + label.name;
            CAPTURE(define);
            CHECK(executable_block.find(define) != std::string::npos);
            CHECK(executable_block.find(define + "\nM486 S-1") != std::string::npos);
        }
        CHECK(named_objects == labels.size());
        constexpr size_t buddy_max_cmd_size = 96;
        CAPTURE(longest_m486);
        CHECK_FALSE(longest_m486.empty());
        // The buffer holds the command and its terminator.
        CHECK(longest_m486.size() < buddy_max_cmd_size);
    }
}

TEST_CASE("The pressure advance line test labels no objects on any flavor", "[GCode]")
{
    const std::string  flavor = GENERATE(as<std::string>{}, "klipper", "marlin", "marlin2", "reprapfirmware");
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"gcode_flavor", flavor}, {"exclude_object", "1"}});
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    Calib_Params params;
    params.mode = CalibMode::Calib_PA_Line;
    print.set_calib_params(params);

    GCodeProcessorResult result;
    const std::string    gcode = Test::gcode(print, result);
    const size_t         end   = gcode.find("; EXECUTABLE_BLOCK_END");
    REQUIRE(end != std::string::npos);
    const std::string executable_block = gcode.substr(0, end);

    // The absences below would also hold with labeling switched off, or with nothing on the plate.
    REQUIRE(print.config().exclude_object.value);
    REQUIRE_FALSE(print.objects().empty());
    if (print.is_BBL_printer()) {
        // Bambu skip-object is disabled whenever calib_mode is not Calib_None.
        REQUIRE_FALSE(result.label_object_enabled);
    } else {
        // Edge copies m_enable_exclude_object into the result only for Bambu printers.
        REQUIRE_FALSE(result.label_object_enabled);
    }

    CAPTURE(flavor);
    // The line test prints its own pattern instead of the objects, so none of them start or stop.
    CHECK(executable_block.find("EXCLUDE_OBJECT") == std::string::npos);
    CHECK(executable_block.find("M486") == std::string::npos);
}

namespace {

float second_move_extrusion(GCodeReader &reader)
{
    float extrusion = -1.f;
    reader.parse_buffer("G1 X1 E1\nG1 X2 E1\n", [&extrusion](GCodeReader &reader, const GCodeReader::GCodeLine &line) {
        extrusion = line.dist_E(reader);
    });
    return extrusion;
}

} // namespace

TEST_CASE("A G-code reader measures extrusion as relative or absolute as its config says", "[GCodeReader]")
{
    for (const bool relative : {false, true}) {
        DYNAMIC_SECTION((relative ? "relative E" : "absolute E")) {
            const float expected = relative ? 1.f : 0.f;

            GCodeConfig config;
            config.use_relative_e_distances.value = relative;
            GCodeReader applied;
            applied.apply_config(config);
            CHECK(applied.config().use_relative_e_distances.value == relative);
            CHECK(std::abs(second_move_extrusion(applied) - expected) < 1e-6f);

            DynamicPrintConfig dynamic;
            dynamic.set_key_value("use_relative_e_distances", new ConfigOptionBool(relative));
            GCodeReader applied_dynamic;
            applied_dynamic.apply_config(dynamic);
            CHECK(std::abs(second_move_extrusion(applied_dynamic) - expected) < 1e-6f);

            GCodeReader copy = applied;
            CHECK(copy.config().use_relative_e_distances.value == relative);
            CHECK(std::abs(second_move_extrusion(copy) - expected) < 1e-6f);
        }
    }
}

TEST_CASE("A G-code reader without a config uses the default one", "[GCodeReader]")
{
    const bool  relative = GCodeConfig().use_relative_e_distances.value;
    GCodeReader reader;
    CHECK(reader.config().use_relative_e_distances.value == relative);
    CHECK(std::abs(second_move_extrusion(reader) - (relative ? 1.f : 0.f)) < 1e-6f);
}

// Orca #11462: an outer wall whose speed falls inside the resonance avoidance band leaves it the
// nearer way: the lower half of the band is slowed down to "min", the upper half sped up to "max".
// EDGE: the speed-up only happens when the filament's max volumetric speed allows "max".
TEST_CASE("Resonance avoidance moves outer wall speeds out of the band the nearer way", "[GCode][ResonanceAvoidance]")
{
    // Feedrates (mm/min) of the outer wall extrusions above the first layers.
    auto outer_wall_feedrates = [](double outer_wall_speed, double max_volumetric_speed) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({
            {"resonance_avoidance",           "1"},
            {"min_resonance_avoidance_speed", "70"},
            {"max_resonance_avoidance_speed", "120"},
            {"outer_wall_speed",              std::to_string(outer_wall_speed)},
            {"filament_max_volumetric_speed", std::to_string(max_volumetric_speed)},
            {"slow_down_layer_time",          "0"},
            {"slow_down_layers",              "0"},
            {"skirt_loops",                   "0"},
            {"brim_type",                     "no_brim"},
            {"gcode_flavor",                  "marlin"},
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        print.is_BBL_printer() = false;
        const std::string gcode = Test::gcode(print);

        std::set<int> feedrates;
        int           layer       = 0;
        bool          outer_wall  = false;
        double        feedrate    = 0.;
        GCodeReader   reader;
        reader.parse_buffer(gcode, [&](GCodeReader &, const GCodeReader::GCodeLine &line) {
            const std::string &raw = line.raw();
            if (raw.rfind(";LAYER_CHANGE", 0) == 0)
                ++layer;
            else if (raw.rfind(";TYPE:", 0) == 0)
                outer_wall = raw.rfind(";TYPE:Outer wall", 0) == 0;
            if (!line.cmd_is("G1"))
                return;
            if (line.has_f())
                feedrate = line.f();
            if (outer_wall && layer > 3 && line.has_e() && line.e() > 0. && (line.has_x() || line.has_y()))
                feedrates.insert(int(std::lround(feedrate)));
        });
        return feedrates;
    };

    // Lower half of the band (70..95): down to "min".
    CHECK(outer_wall_feedrates(80., 200.) == std::set<int>{70 * 60});
    // Upper half (95..120): up to "max" (it used to be slowed down to "min" too).
    CHECK(outer_wall_feedrates(110., 200.) == std::set<int>{120 * 60});
    // Above the band: untouched.
    CHECK(outer_wall_feedrates(130., 200.) == std::set<int>{130 * 60});
    // Upper half, but the filament cannot be pushed through at "max" (8 mm^3/s caps them at about 105 mm/s,
    // inside the upper half): down to "min" as before rather than over the volumetric limit.
    CHECK(outer_wall_feedrates(110., 8.) == std::set<int>{70 * 60});
}

// Orca #11491: bed_mesh_probe_count counts probe points, and n intervals of at most
// bed_mesh_probe_distance need n + 1 of them. The count used to be one short, so the points of an
// adaptive mesh were spaced wider than the distance asked for.
TEST_CASE("Adaptive bed mesh probe points are no further apart than the probe distance", "[GCode][BedMesh]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"bed_mesh_probe_distance", "5x5"},
        {"skirt_loops",             "0"},
        {"brim_type",               "no_brim"},
        {"gcode_flavor",            "marlin"},
    });
    config.set_key_value("machine_start_gcode",
                         new ConfigOptionString("; MESH_SIZE {first_layer_print_size[0]} {first_layer_print_size[1]}\n"
                                                "; PROBE_COUNT {bed_mesh_probe_count[0]} {bed_mesh_probe_count[1]}\n"));
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    const std::string gcode = Test::gcode(print);

    const size_t size_pos  = gcode.find("; MESH_SIZE ");
    const size_t count_pos = gcode.find("; PROBE_COUNT ");
    REQUIRE(size_pos != std::string::npos);
    REQUIRE(count_pos != std::string::npos);
    double size_x = 0., size_y = 0.;
    int    count_x = 0, count_y = 0;
    {
        std::istringstream in(gcode.substr(size_pos + 12, gcode.find('\n', size_pos) - size_pos - 12));
        in >> size_x >> size_y;
    }
    {
        std::istringstream in(gcode.substr(count_pos + 14, gcode.find('\n', count_pos) - count_pos - 14));
        in >> count_x >> count_y;
    }
    CAPTURE(size_x, size_y, count_x, count_y);
    REQUIRE(size_x > 15.);
    REQUIRE(size_y > 15.);
    // Spacing within the distance, and no more points than that needs.
    CHECK(size_x / (count_x - 1) <= 5. + EPSILON);
    CHECK(size_y / (count_y - 1) <= 5. + EPSILON);
    CHECK(count_x == int(std::ceil(size_x / 5.)) + 1);
    CHECK(count_y == int(std::ceil(size_y / 5.)) + 1);
}

// Orca #13703: on a multi-toolhead printer (not SEMM, no multi-tool ramming) using the Type 2
// wipe tower (WipeTower2, every non-BBL printer such as the U1), the tool change is emitted in
// place unless "tool_change_on_wipe_tower" is on; then the head travels to the tower first.
// Default off, so the default G-code is unchanged.
static std::string slice_toolchanger_two_colour(bool tool_change_on_wipe_tower)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values    = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values     = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values      = {0.4, 0.4};
    config.option<ConfigOptionBools>("filament_multitool_ramming")->values = {false, false};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values                = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values                = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.option<ConfigOptionBool>("tool_change_on_wipe_tower")->value      = tool_change_on_wipe_tower;
    config.set_deserialize_strict({
        {"skirt_loops",                0},
        {"brim_type",                  "no_brim"},
        {"gcode_comments",             "1"},
        {"machine_start_gcode",        ""},
        {"change_filament_gcode",      ""},
        {"layer_height",               "0.2"},
        {"initial_layer_print_height", "0.2"},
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
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE_FALSE(print.is_BBL_printer());
    REQUIRE(print.has_wipe_tower());
    return Test::gcode(print);
}

static size_t count_substr(const std::string &s, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = s.find(needle); pos != std::string::npos; pos = s.find(needle, pos + needle.size()))
        ++n;
    return n;
}

static size_t count_tool_lines(const std::string &gcode)
{
    size_t             n = 0;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line))
        if (line.size() >= 2 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
            ++n;
    return n;
}

TEST_CASE("Tool change on wipe tower forces the travel to the Type 2 tower before Tx", "[GCode][WipeTower][U1C]")
{
    const std::string off = slice_toolchanger_two_colour(false);
    const std::string on  = slice_toolchanger_two_colour(true);
    const size_t travels_off = count_substr(off, "Travel to a Wipe Tower");
    const size_t travels_on  = count_substr(on, "Travel to a Wipe Tower");
    const size_t tools_off   = count_tool_lines(off);
    const size_t tools_on    = count_tool_lines(on);
    CAPTURE(travels_off, travels_on, tools_off, tools_on);
    REQUIRE(tools_off > 2);
    // Same tool changes either way; the option only adds the travel.
    CHECK(tools_on == tools_off);
    CHECK(travels_on > travels_off);
    // Every tool change after the first one now goes through the tower.
    CHECK(travels_on + 1 >= tools_on);
}

// Type 2 tower with no sparse layers, so the tower is below the layer on changes after skipped
// layers: a U1-like toolchanger, two 20 mm cubes, the second in filament 2 below 1 mm and between
// 6 and 7 mm. The tool change goes over the tower (tool_change_on_wipe_tower). `extra` is set last.
static std::string slice_toolchanger_low_tower(bool ramming, const std::vector<std::pair<std::string, std::string>> &extra = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values         = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values          = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values           = {0.4, 0.4};
    config.option<ConfigOptionBools>("filament_multitool_ramming")->values = {ramming, ramming};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values                = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values                = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.option<ConfigOptionBool>("tool_change_on_wipe_tower")->value      = true;
    config.set_deserialize_strict({
        {"wipe_tower_no_sparse_layers", "1"},
        // The objects rise far above the compacted tower; let "No sparse layers" accept that.
        {"extruder_clearance_height_to_lid", "40"},
        {"extruder_clearance_height_to_rod", "40"},
        {"skirt_loops",                 0},
        {"brim_type",                   "no_brim"},
        {"gcode_comments",              "1"},
        {"machine_start_gcode",         ""},
        {"change_filament_gcode",       ""},
        {"layer_height",                "0.2"},
        {"initial_layer_print_height",  "0.2"},
    });
    for (const auto &[key, value] : extra)
        config.set_deserialize_strict(key, value);

    Print print;
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(mesh(TestMesh::cube_20x20x20));
        object->config.set("extruder", 1);
        // Beyond the toolhead radius from the tower, so only the lid and rod clearances limit them.
        object->add_instance()->set_offset(Vec3d(110. + 40. * i, 120., 0.));
        object->ensure_on_bed();
        if (i == 1)
            for (const t_layer_height_range range : {t_layer_height_range{0., 1.}, t_layer_height_range{6., 7.}}) {
                DynamicPrintConfig range_config;
                range_config.set_key_value("extruder", new ConfigOptionInt(2));
                range_config.set_key_value("layer_height", new ConfigOptionFloat(0.2));
                object->layer_config_ranges[range].assign_config(std::move(range_config));
            }
    }
    print.apply(model, config);
    print.set_status_silent();
    REQUIRE_FALSE(print.is_BBL_printer());
    REQUIRE(print.has_wipe_tower());
    return Test::gcode(print);
}

struct LowTowerChange
{
    double layer_z      = 0.; // the layer the change is made on
    double min_z_before = 0.; // lowest nozzle Z from the layer's last print move up to the Tn line
    bool   extruded_low = false; // something was extruded below the layer before the Tn line
    double min_z_after  = 0.; // lowest nozzle Z from the Tn line to the end of the tool change block
};

static std::vector<LowTowerChange> low_tower_changes(const std::string &gcode)
{
    std::vector<LowTowerChange> out;
    std::istringstream          in(gcode);
    std::string                 line;
    double                      z = 0., layer_z = -1., window_min = DBL_MAX;
    bool                        window_low_extrusion = false;
    LowTowerChange             *open                 = nullptr;
    auto                        read = [](const std::string &l, char axis, double &v) {
        size_t p = l.find(std::string(" ") + axis);
        if (p == std::string::npos)
            return false;
        v = std::atof(l.c_str() + p + 2);
        return true;
    };
    while (std::getline(in, line)) {
        const std::string code = line.substr(0, line.find(';'));
        if (line.rfind(";Z:", 0) == 0) {
            layer_z              = std::atof(line.c_str() + 3);
            window_min           = DBL_MAX;
            window_low_extrusion = false;
            continue;
        }
        if (line.find("; CP TOOLCHANGE END") != std::string::npos) {
            open                 = nullptr;
            window_min           = DBL_MAX;
            window_low_extrusion = false;
            continue;
        }
        if (code.size() >= 2 && code[0] == 'T' && std::isdigit(static_cast<unsigned char>(code[1])) && layer_z > 0.) {
            // Only the moves since the window opened: ";Z:" comes before the move up to the layer.
            out.push_back({layer_z, window_min == DBL_MAX ? z : window_min, window_low_extrusion, z});
            open = &out.back();
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        double     v;
        const bool zmove = read(code, 'Z', v);
        if (zmove)
            z = v;
        const bool xy = read(code, 'X', v) || read(code, 'Y', v);
        if (! zmove && ! xy)
            continue; // a retract or a feedrate: the nozzle does not move
        double     e  = 0.;
        const bool extrudes = xy && read(code, 'E', e) && e > 0.;
        if (open != nullptr) {
            open->min_z_after = std::min(open->min_z_after, z);
        } else {
            window_min = std::min(window_min, z);
            if (extrudes && z < layer_z - 0.5)
                window_low_extrusion = true;
        }
    }
    return out;
}

TEST_CASE("A tool change with no ram does not go down to a lower Type 2 tower before the change", "[GCode][WipeTower][U1C]")
{
    const std::vector<LowTowerChange> changes = low_tower_changes(slice_toolchanger_low_tower(false));
    size_t below = 0;
    for (const LowTowerChange &c : changes) {
        CAPTURE(c.layer_z, c.min_z_before, c.min_z_after);
        // Nothing is laid at the tower before the change: the nozzle stays at the layer's height up to Tn.
        CHECK(c.min_z_before >= c.layer_z - 1e-3);
        CHECK_FALSE(c.extruded_low);
        if (c.min_z_after < c.layer_z - 1.)
            ++below;
    }
    // The case is exercised: some changes print on a tower more than 1 mm below the layer.
    CHECK(below > 0);
}

TEST_CASE("A tool change with a ram still goes down to a lower Type 2 tower to ram there", "[GCode][WipeTower][U1C]")
{
    const std::vector<LowTowerChange> changes = low_tower_changes(slice_toolchanger_low_tower(true));
    size_t rammed_low = 0;
    for (const LowTowerChange &c : changes)
        if (c.extruded_low)
            ++rammed_low;
    CHECK(rammed_low > 0);
}

// A tool change whose result carries tower extrusion in front of the change: the layer finish laid first
// (the change goes into a support or soluble filament) or a banded tower's band fill of the start filament.
struct FrontFillChange
{
    double layer_z        = 0.;      // the layer the change is made on
    size_t front          = 0;       // tower extrusions from the result's start up to the Tn line
    double front_min_z    = DBL_MAX; // their lowest and highest nozzle Z
    double front_max_z    = -DBL_MAX;
    bool   restore_before = false;   // "Restore layer Z before toolchange" after them, before Tn
    double tower_z        = -1.;     // Z of the first extrusion after Tn (the tower's layer)
    bool   force_after    = false;   // "Force restore layer Z" between Tn and that extrusion
};

static std::vector<FrontFillChange> front_fill_changes(const std::string &gcode)
{
    std::vector<FrontFillChange> out;
    std::istringstream           in(gcode);
    std::string                  line;
    double                       z = 0., layer_z = -1.;
    bool                         in_tower = false, relative = false;
    FrontFillChange              window;   // the result being read, up to its Tn
    FrontFillChange             *open = nullptr;
    auto                         read = [](const std::string &l, char axis, double &v) {
        size_t p = l.find(std::string(" ") + axis);
        if (p == std::string::npos)
            return false;
        v = std::atof(l.c_str() + p + 2);
        return true;
    };
    while (std::getline(in, line)) {
        const std::string code = line.substr(0, line.find(';'));
        if (line.rfind(";Z:", 0) == 0) {
            layer_z = std::atof(line.c_str() + 3);
            window  = {};
            continue;
        }
        if (line.find("WIPE_TOWER_START") != std::string::npos) {
            in_tower = true;
            continue;
        }
        if (line.find("WIPE_TOWER_END") != std::string::npos) {
            in_tower = false;
            continue;
        }
        if (line.find("; CP TOOLCHANGE END") != std::string::npos) {
            open   = nullptr;
            window = {};
            continue;
        }
        if (line.find("Restore layer Z before toolchange") != std::string::npos && window.front > 0)
            window.restore_before = true;
        if (line.find("Force restore layer Z") != std::string::npos && open != nullptr && open->tower_z < 0.)
            open->force_after = true;
        if (code.rfind("G91", 0) == 0) {
            relative = true;
            continue;
        }
        if (code.rfind("G90", 0) == 0) {
            relative = false;
            continue;
        }
        if (code.size() >= 2 && code[0] == 'T' && std::isdigit(static_cast<unsigned char>(code[1])) && layer_z > 0.) {
            window.layer_z = layer_z;
            out.push_back(window);
            open   = &out.back();
            window = {};
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        double     v;
        if (read(code, 'Z', v))
            z = relative ? z + v : v;
        const bool xy       = read(code, 'X', v) || read(code, 'Y', v);
        double     e        = 0.;
        const bool extrudes = xy && read(code, 'E', e) && e > 0.;
        if (! extrudes)
            continue;
        if (open != nullptr) {
            if (open->tower_z < 0.)
                open->tower_z = z;
        } else if (in_tower) {
            ++window.front;
            window.front_min_z = std::min(window.front_min_z, z);
            window.front_max_z = std::max(window.front_max_z, z);
        } else
            window = {}; // an object extrusion: the tower result has not started yet
    }
    return out;
}

// The front extrusion must be laid on the tower, at its height, not at the layer's height above it: the change
// does not ram, but the result still goes down to the tower before the change, lifts for it and comes back down.
static void check_front_fill_on_low_tower(const std::vector<FrontFillChange> &changes)
{
    size_t exercised = 0;
    for (const FrontFillChange &c : changes) {
        if (c.front == 0 || c.tower_z < 0. || c.tower_z > c.layer_z - 1.)
            continue;
        ++exercised;
        CAPTURE(c.layer_z, c.front, c.front_min_z, c.front_max_z, c.tower_z);
        CHECK(c.front_max_z <= c.tower_z + 1e-3);
        CHECK(c.front_min_z >= c.tower_z - 1e-3);
        CHECK(c.restore_before);
        CHECK(c.force_after);
    }
    // The case is exercised: some changes on a tower more than 1 mm below the layer lay tower extrusion first.
    CHECK(exercised > 0);
}

TEST_CASE("A no-ram change with the layer finish in front prints that finish on the lower Type 2 tower", "[GCode][WipeTower][U1C]")
{
    // Filament 2 is a support filament: the layer's finish is laid by filament 1 before the change into it.
    for (const char *on_tower : {"1", "0"}) {
        CAPTURE(on_tower);
        check_front_fill_on_low_tower(front_fill_changes(slice_toolchanger_low_tower(
            false, {{"filament_is_support", "0,1"}, {"wipe_tower_material_blocks", "0"}, {"tool_change_on_wipe_tower", on_tower}})));
    }
}

TEST_CASE("A no-ram change with a band fill in front prints that fill on the lower banded Type 2 tower", "[GCode][WipeTower][U1C]")
{
    // PLA and PETG: a banded tower; the start filament fills its own band before the change into the other one.
    for (const char *on_tower : {"1", "0"}) {
        CAPTURE(on_tower);
        check_front_fill_on_low_tower(front_fill_changes(slice_toolchanger_low_tower(
            false, {{"filament_type", "PLA;PETG"}, {"wipe_tower_material_blocks", "1"}, {"tool_change_on_wipe_tower", on_tower}})));
    }
}

// Orca #16422: firmwares read the compatibility header lines, so they must describe the filament
// the plate prints, not filament 1. Edge keeps first_layer_bed_temperature as the max of used
// filaments (U1 always heats to the highest bed temp).
static DynamicPrintConfig two_filament_header_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        { "nozzle_diameter",                   "0.4,0.4" },
        { "filament_diameter",                 "1.75,1.75" },
        { "enable_prime_tower",                "0" },
        { "single_extruder_multi_material",    "1" },
        { "nozzle_temperature_initial_layer",  "200,250" },
        { "nozzle_temperature",                "200,250" },
        { "supertack_plate_temp_initial_layer","60,100" },
        { "cool_plate_temp_initial_layer",     "60,100" },
        { "textured_cool_plate_temp_initial_layer", "60,100" },
        { "eng_plate_temp_initial_layer",      "60,100" },
        { "hot_plate_temp_initial_layer",      "60,100" },
        { "textured_plate_temp_initial_layer", "60,100" },
        { "skirt_loops",                       "0" },
        { "brim_type",                         "no_brim" },
        { "enable_support",                    "0" },
        { "layer_change_gcode",                "G92 E0\n" },
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = { "#FF0000", "#0000FF" };
    return config;
}

static int header_int(const std::string &gcode, const std::string &key)
{
    const std::string token = "; " + key + " = ";
    const size_t pos = gcode.find(token);
    REQUIRE(pos != std::string::npos);
    return std::stoi(gcode.substr(pos + token.size()));
}

TEST_CASE("The G-code header names the first layer temperatures of the filament the plate prints", "[GCode][U1]")
{
    DynamicPrintConfig config = two_filament_header_config();
    config.set_deserialize_strict({
        { "wall_filament",          "2" },
        { "sparse_infill_filament", "2" },
        { "solid_infill_filament",  "2" },
    });
    const std::string gcode = slice({ TestMesh::cube_20x20x20 }, config);
    CHECK(header_int(gcode, "first_layer_bed_temperature") == 100);
    CHECK(header_int(gcode, "first_layer_temperature") == 250);
}

TEST_CASE("The BBL G-code header names the first layer temperatures on a single-filament plate", "[GCode][U1]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "enable_prime_tower",                     "0" },
        { "nozzle_temperature_initial_layer",       "215" },
        { "nozzle_temperature",                     "215" },
        { "supertack_plate_temp_initial_layer",     "55" },
        { "cool_plate_temp_initial_layer",          "55" },
        { "textured_cool_plate_temp_initial_layer", "55" },
        { "eng_plate_temp_initial_layer",           "55" },
        { "hot_plate_temp_initial_layer",           "55" },
        { "textured_plate_temp_initial_layer",      "55" },
        { "skirt_loops",                            "0" },
        { "brim_type",                              "no_brim" },
        { "enable_support",                         "0" },
        { "layer_change_gcode",                     "G92 E0\n" },
    });

    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    print.is_BBL_printer() = true;
    REQUIRE(print.extruders(true).size() == 1);

    const std::string gcode = Test::gcode(print);
    CHECK(header_int(gcode, "first_layer_bed_temperature") == 55);
    CHECK(header_int(gcode, "first_layer_temperature") == 215);
}

TEST_CASE("The G-code header names the first object's filament when printing by object", "[GCode][U1]")
{
    DynamicPrintConfig config = two_filament_header_config();
    config.set_deserialize_strict({ { "print_sequence", "by object" } });

    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20, TestMesh::cube_20x20x20 }, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[0]->config.set("extruder", 2);
    model.objects[1]->config.set("extruder", 1);
    print.apply(model, config);

    const std::string gcode = Test::gcode(print);

    const size_t first_t1 = gcode.find("\nT1");
    const size_t first_t0 = gcode.find("\nT0");
    REQUIRE(first_t1 != std::string::npos);
    REQUIRE(first_t0 != std::string::npos);
    REQUIRE(first_t1 < first_t0);

    CHECK(header_int(gcode, "first_layer_bed_temperature") == 100);
    CHECK(header_int(gcode, "first_layer_temperature") == 250);
}

// Orca #12781: wipe_tower_type. Bambu Lab printers always get the Type1 tower; every other printer
// follows the option, Type2 by default, and a Type1 override slices with the Bambu-style tower.
namespace {

DynamicPrintConfig two_filament_tower_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = true;
    config.option<ConfigOptionFloats>("wipe_tower_x")->values                = {15.};
    config.option<ConfigOptionFloats>("wipe_tower_y")->values                = {15.};
    config.option<ConfigOptionFloat>("prime_tower_width")->value             = 35.;
    config.set_deserialize_strict({
        {"skirt_loops",                0},
        {"brim_type",                  "no_brim"},
        {"machine_start_gcode",        ""},
        {"wipe_tower_wall_type",       "rectangle"},
        {"layer_height",               "0.2"},
        {"initial_layer_print_height", "0.2"},
    });
    return config;
}

void two_cube_model(Model &model)
{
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
}

} // namespace

TEST_CASE("Print::wipe_tower_type is Type1 on Bambu Lab printers and follows the option elsewhere", "[GCode][WipeTower][WipeTowerType]")
{
    for (const char *value : {"type1", "type2"}) {
        DYNAMIC_SECTION(value) {
            DynamicPrintConfig config = two_filament_tower_config();
            config.set_deserialize_strict("wipe_tower_type", value);
            Print print;
            Model model;
            two_cube_model(model);
            print.apply(model, config);

            print.is_BBL_printer() = true;
            CHECK(print.wipe_tower_type() == WipeTowerType::Type1);

            print.is_BBL_printer() = false;
            CHECK(print.wipe_tower_type() == (std::string(value) == "type1" ? WipeTowerType::Type1 : WipeTowerType::Type2));
        }
    }

    SECTION("default") {
        DynamicPrintConfig config = two_filament_tower_config();
        Print print;
        Model model;
        two_cube_model(model);
        print.apply(model, config);
        CHECK(print.wipe_tower_type() == WipeTowerType::Type2);
    }
}

TEST_CASE("A Type1 override on a non-Bambu printer slices with compatible G-code tags", "[GCode][WipeTower][WipeTowerType]")
{
    auto slice = [](const char *type, bool bbl) {
        DynamicPrintConfig config = two_filament_tower_config();
        config.set_deserialize_strict("wipe_tower_type", type);
        Print print;
        Model model;
        two_cube_model(model);
        print.apply(model, config);
        print.is_BBL_printer() = bbl;
        print.set_status_silent();
        REQUIRE(print.has_wipe_tower());
        return Test::gcode(print);
    };

    // The tower G-code of the whole print: every line between a toolchange start and its end. The
    // header (time stamp) and the config block (which names the option) are left out.
    auto tower = [](const std::string &gcode) {
        std::string out;
        for (size_t start = gcode.find("; CP TOOLCHANGE START"); start != std::string::npos;
             start = gcode.find("; CP TOOLCHANGE START", start + 1)) {
            const size_t end = gcode.find("; CP TOOLCHANGE END", start);
            if (end == std::string::npos)
                break;
            out += gcode.substr(start, end - start);
        }
        return out;
    };

    const std::string type1 = slice("type1", false);
    const std::string type2 = slice("type2", false);
    REQUIRE(! tower(type1).empty());
    REQUIRE(! tower(type2).empty());
    // The override changes the tower.
    CHECK(tower(type1) != tower(type2));
    // Edge: the Type1 tower writes the tags the non-Bambu export reads, so the preview and the
    // statistics see it as a prime tower.
    CHECK(type1.find(";TYPE:Prime tower") != std::string::npos);
    CHECK(type1.find("; FEATURE: Prime tower") == std::string::npos);

    // A Bambu Lab printer ignores the option and keeps its own tags.
    const std::string bbl_type2 = slice("type2", true);
    CHECK(bbl_type2.find("; FEATURE: Prime tower") != std::string::npos);
    CHECK(bbl_type2.find(";TYPE:Prime tower") == std::string::npos);
    CHECK(tower(bbl_type2) == tower(slice("type1", true)));
}

// ORCA #16719: upstream also rewrote the E conversion in _extrude; Edge keeps its division by the
// resolved flow ratio (per-filament flow, U1 high-flow design) and only adds the validation. The ratio
// must still scale the extruded length exactly once.
TEST_CASE("The filament flow ratio scales the extruded length once", "[GCode]")
{
    // Retraction off, so every positive relative E move is extrusion and scales with the ratio.
    auto extruded_length = [](double flow_ratio) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({ { "use_relative_e_distances", "1" }, { "retraction_length", "0" }, { "wipe", "0" } });
        config.option<ConfigOptionFloats>("filament_flow_ratio")->values = { flow_ratio };
        double total = 0.;
        GCodeReader reader;
        reader.parse_buffer(slice({ TestMesh::cube_20x20x20 }, config),
                            [&](GCodeReader &, const GCodeReader::GCodeLine &line) {
                                if ((line.cmd_is("G1") || line.cmd_is("G2") || line.cmd_is("G3")) && line.has_e() && line.e() > 0.f)
                                    total += line.e();
                            });
        return total;
    };

    const double full = extruded_length(1.);
    REQUIRE(full > 0.);
    const double ratio = extruded_length(0.9) / full;
    CHECK(std::abs(ratio - 0.9) < 0.9e-3);
}

// Orca #16898: a temperature tower re-targets the hotend at every layer. On a multi-tool
// printer that command has to name the tool printing the tower: a bare M104 goes to
// whichever tool the firmware considers active. Edge maps the filament through
// temperature_tool_for_filament (physical hotend on U1 / Bambu). A single-tool printer
// and SEMM keep the bare form — the writer already drops T for those.
TEST_CASE("The temperature tower steps the temperature of the tool printing it", "[GCode][Calib]")
{
    const bool multi_tool = GENERATE(false, true);
    DYNAMIC_SECTION((multi_tool ? "two tools, the tower on the second one (filament 2 -> T1)" : "one tool")) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        if (multi_tool) {
            config.set_num_extruders(2);
            config.set_num_filaments(2);
            config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
            config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
            config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
        }
        config.set_deserialize_strict({
            {"skirt_loops",                      0},
            {"brim_type",                        "no_brim"},
            {"single_extruder_multi_material",   0},
            {"enable_prime_tower",               0},
            {"nozzle_temperature_initial_layer", multi_tool ? "230,230" : "230"},
            {"nozzle_temperature",               multi_tool ? "230,230" : "230"},
            // Without the end G-code's heater-off M104 S0, every temperature command after the
            // first layer change is the tower's. Edge steps 5 °C every 10.001 mm of Z
            // (start - floor(z / 10.001) * 5), so a 20 mm cube is the 230 and 225 bands.
            {"machine_end_gcode",                ""},
        });

        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20}, print, model, config);
        if (multi_tool) {
            REQUIRE(model.objects.size() == 1);
            model.objects.front()->config.set("extruder", 2);
            print.apply(model, config);
        }
        Calib_Params params;
        params.mode  = CalibMode::Calib_Temp_Tower;
        params.start = 230;
        params.end   = 190;
        params.step  = 5;
        print.set_calib_params(params);
        const std::string gcode = Test::gcode(print);

        const size_t layers_begin = gcode.find(";LAYER_CHANGE");
        REQUIRE(layers_begin != std::string::npos);
        const std::regex      temperature_command(R"(^M10[49] S(\d+)(?: T(\d+))?)");
        std::set<int>         temperatures;
        std::set<std::string> tools;
        std::istringstream    stream(gcode.substr(layers_begin));
        for (std::string line; std::getline(stream, line);) {
            std::smatch m;
            if (!std::regex_search(line, m, temperature_command))
                continue;
            temperatures.insert(std::stoi(m[1]));
            tools.insert(m[2].matched ? m[2].str() : "none");
        }
        CHECK(temperatures == std::set<int>{225, 230});
        CHECK(tools == std::set<std::string>{multi_tool ? "1" : "none"});
    }
}

static DynamicPrintConfig two_filament_bed_temp_config(const std::string &first_layer_temps, const std::string &later_temps)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.set_deserialize_strict({
        {"nozzle_diameter",                        "0.4,0.4"},
        {"filament_diameter",                      "1.75,1.75"},
        {"enable_prime_tower",                     "0"},
        {"single_extruder_multi_material",         "1"},
        {"curr_bed_type",                          "High Temp Plate"},
        {"supertack_plate_temp_initial_layer",     first_layer_temps},
        {"cool_plate_temp_initial_layer",          first_layer_temps},
        {"textured_cool_plate_temp_initial_layer", first_layer_temps},
        {"eng_plate_temp_initial_layer",           first_layer_temps},
        {"hot_plate_temp_initial_layer",           first_layer_temps},
        {"textured_plate_temp_initial_layer",      first_layer_temps},
        {"supertack_plate_temp",                   later_temps},
        {"cool_plate_temp",                        later_temps},
        {"textured_cool_plate_temp",               later_temps},
        {"eng_plate_temp",                         later_temps},
        {"hot_plate_temp",                         later_temps},
        {"textured_plate_temp",                    later_temps},
        {"skirt_loops",                            "0"},
        {"brim_type",                              "no_brim"},
        {"layer_height",                           "0.2"},
        {"initial_layer_print_height",             "0.2"},
        {"layer_change_gcode",                     "G92 E0\n"},
        {"machine_start_gcode",                    "M190 S{bed_temperature_initial_layer_single}\n"},
    });
    config.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000", "#0000FF"};
    return config;
}

static std::vector<int> bed_command_temps(const std::string &gcode)
{
    std::vector<int> temps;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        if (line.compare(0, 6, "M140 S") == 0 || line.compare(0, 6, "M190 S") == 0)
            temps.push_back(std::stoi(line.substr(6)));
    }
    return temps;
}

static std::string join_ints(const std::vector<int> &values)
{
    std::ostringstream out;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i)
            out << ',';
        out << values[i];
    }
    return out.str();
}

// Orca #16770: a filament that starts above the first layer, such as a support interface,
// never touches the bed. Heating the bed to its temperature would soften the filament the
// part stands on, so only first-layer filaments count.
TEST_CASE("The highest temperature bed policy ignores filaments that start above the first layer", "[GCode][BedTemperature]")
{
    // Filament 1: bed 65 on the first layer, 60 after it. Filament 2: bed 100. A 30 mm cap on
    // a 10 mm tall stem prints with filament 1 and is supported from the bed, the support with
    // filament 1 and its interface under the cap with filament 2.
    TriangleMesh mesh = make_cube(10, 10, 10);
    mesh.translate(10, 10, 0);
    TriangleMesh cap = make_cube(30, 30, 2);
    cap.translate(0, 0, 10);
    mesh.merge(cap);

    DynamicPrintConfig config = two_filament_bed_temp_config("65,100", "60,100");
    config.set_deserialize_strict({
        {"enable_support",             "1"},
        {"support_type",               "normal(auto)"},
        {"support_threshold_angle",    "30"},
        {"support_filament",           "1"},
        {"support_interface_filament", "2"},
    });

    const std::string gcode = Test::slice({mesh}, config);
    REQUIRE(gcode.find("\nT1") != std::string::npos);

    const std::vector<int> bed_temps = bed_command_temps(gcode);
    INFO("bed temperatures: " << join_ints(bed_temps));
    REQUIRE_FALSE(bed_temps.empty());
    CHECK(bed_temps.front() == 65);
    CHECK(std::find(bed_temps.begin(), bed_temps.end(), 60) != bed_temps.end());
    CHECK(std::find(bed_temps.begin(), bed_temps.end(), 100) == bed_temps.end());
}

// change_filament_gcode receives the flush both as a total, flush_length, and split into chunks of
// about 135 mm³, flush_length_1..4. Profiles purge the chunks, so a flush too small to round up to
// one chunk must still land in flush_length_1 instead of being dropped.
// Edge: no multifilament_config / slice_with_object_overrides harness; two cubes plus a re-apply,
// same as the by-object header case in this file. The type1 tower path also clamps purge volume to
// 100 mm³, so 30/50 mm³ only fail on the by-object path without the fix.
TEST_CASE("The flush chunks add up to the whole flush, however small", "[GCode][MultiFilament]")
{
    const std::string path   = GENERATE(as<std::string>{}, "direct", "type1");
    const double      volume = GENERATE(30., 50., 100., 300., 1000.);
    CAPTURE(path, volume);

    const std::string flush = "0," + std::to_string(volume) + "," + std::to_string(volume) + ",0";
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.set_deserialize_strict({
        { "change_filament_gcode", "; FLUSH {flush_length} {flush_length_1} {flush_length_2} {flush_length_3} {flush_length_4}\n" },
        { "flush_volumes_matrix",  flush },
        { "flush_multiplier",      1 },
        { "skirt_loops",           0 },
        { "brim_type",             "no_brim" },
        { "layer_change_gcode",    "G92 E0\n" },
        { "enable_support",        0 },
    });
    if (path == "direct")
        config.set_deserialize_strict({ { "print_sequence", "by object" }, { "enable_prime_tower", false } });
    else
        config.set_deserialize_strict({
            { "enable_prime_tower", true },
            { "wipe_tower_type",    "type1" },
            { "prime_tower_width",  35 },
            { "wipe_tower_x",       15 },
            { "wipe_tower_y",       15 },
        });

    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20, TestMesh::cube_20x20x20 }, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[0]->config.set("extruder", 1);
    model.objects[1]->config.set("extruder", 2);
    print.apply(model, config);

    const std::string gcode = Test::gcode(print);

    size_t flushes = 0;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        double total, chunks[4];
        if (std::sscanf(line.c_str(), "; FLUSH %lf %lf %lf %lf %lf", &total, &chunks[0], &chunks[1], &chunks[2], &chunks[3]) != 5 || total <= 0.)
            continue;
        ++flushes;
        CAPTURE(line);
        CHECK(chunks[0] > 0.);
        CHECK_THAT(chunks[0] + chunks[1] + chunks[2] + chunks[3], Catch::Matchers::WithinRel(total, 1e-3));
    }
    CHECK(flushes > 0);
}

// Orca #16965: on one nozzle with several filaments, the lift limits come from the filament printing. Edge already
// read them that way (EXTRUDER_CONFIG and GCodeWriter::lift() index by the filament), so this guards the behaviour.
TEST_CASE("Z hop follows the lift settings of the filament printing", "[GCode][Retraction]")
{
    // One nozzle, two filaments. Filament 2 overrides one lift setting; filament 1 keeps the printer's default,
    // which lifts on every layer.
    const auto key_value = GENERATE(table<std::string, std::string>({
        {"filament_retract_lift_above", "nil,1"},             // only lift Z above 1 mm
        {"filament_retract_lift_enforce", "nil,Bottom Only"}, // only lift on the first layer
    }));
    const std::string &key   = std::get<0>(key_value);
    const std::string &value = std::get<1>(key_value);
    const int filament = GENERATE(1, 2);
    CAPTURE(key, filament);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.set_deserialize_strict({
        {"z_hop",                      "0.6"},
        {key,                          value},
        {"layer_height",               "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"skirt_loops",                0},
        {"brim_type",                  "no_brim"},
        {"machine_start_gcode",        ""},
    });

    Print print;
    Model model;
    // Two objects, so every layer travels between them with a retraction.
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    for (ModelObject *object : model.objects)
        object->config.set("extruder", filament);
    print.apply(model, config);

    // The heights of the layers with a move that lifts Z above the layer.
    std::set<double>   lift_layers;
    double             layer_z = 0.;
    std::istringstream lines(Test::gcode(print));
    std::string        line;
    const std::regex   z_word(R"(\bZ([-0-9.]+))");
    while (std::getline(lines, line)) {
        if (line.rfind(";Z:", 0) == 0) {
            layer_z = std::stod(line.substr(3));
            continue;
        }
        if (layer_z <= 0. || (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0))
            continue;
        const std::string move = line.substr(0, line.find(';'));
        std::smatch       match;
        if (std::regex_search(move, match, z_word) && std::stod(match[1]) > layer_z + 0.3)
            lift_layers.insert(layer_z);
    }

    REQUIRE_FALSE(lift_layers.empty());
    const double first = *lift_layers.begin();
    const double last  = *lift_layers.rbegin();
    if (filament == 1) {
        CHECK(first < 0.2 + EPSILON);
        CHECK(last > 1.);
    } else if (key == "filament_retract_lift_above")
        CHECK(first > 1. - EPSILON);
    else
        CHECK(last < 0.2 + EPSILON);
}

// Orca #17949: with lifts enforced on top surfaces only, nothing lifts before a top surface is
// printed. The role of the last fill decides it, and the first travel of the print comes before any
// fill, so that role must start empty rather than hold whatever was in memory. (Upstream perturbs
// glibc's new memory to make a missing initial value always show; on MSVC the test only guards the
// behaviour.)
TEST_CASE("A lift enforced on top surfaces only never lifts before the first top surface", "[GCode][Retraction][Orca17949]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"filament_retract_lift_enforce", "Top Only"},
        {"z_hop",                         "0.6"},
        {"retraction_length",             "1"},
        {"layer_height",                  "0.2"},
        {"initial_layer_print_height",    "0.2"},
        {"skirt_loops",                   0},
        {"brim_type",                     "no_brim"},
        {"machine_start_gcode",           ""},
    });

    Print print;
    Model model;
    // Two objects, so the first layer travels between them with a retraction.
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);

    double             layer_z = 0.;
    size_t             first_layer_lifts = 0;
    std::istringstream lines(Test::gcode(print));
    std::string        line;
    const std::regex   z_word(R"(\bZ([-0-9.]+))");
    while (std::getline(lines, line)) {
        if (line.rfind(";Z:", 0) == 0) {
            layer_z = std::stod(line.substr(3));
            continue;
        }
        if (layer_z <= 0. || layer_z > 0.2 + EPSILON || (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0))
            continue;
        const std::string move = line.substr(0, line.find(';'));
        std::smatch       match;
        if (std::regex_search(move, match, z_word) && std::stod(match[1]) > layer_z + 0.3)
            ++ first_layer_lifts;
    }
    CHECK(layer_z > 0.2); // the print has more than the first layer
    CHECK(first_layer_lifts == 0);
}

// Orca #16982: a travel shorter than retraction_minimum_travel still retracts after an outer wall
// when retract_after_outer_wall is on (off by default in EdgeSlicer). Inner-outer-inner puts that short travel
// between the outer wall and the next inner wall.
TEST_CASE("Retract after outer wall retracts on a travel shorter than the threshold", "[GCode][Retraction]")
{
    const bool enabled = GENERATE(false, true);
    CAPTURE(enabled);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "gcode_flavor", "marlin2" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "3" },
        { "wall_sequence", "inner-outer-inner wall" },
        { "top_shell_layers", "0" },
        { "bottom_shell_layers", "0" },
        { "sparse_infill_density", "0%" },
        { "retraction_length", "0.8" },
        { "retraction_minimum_travel", "5" },
        { "retract_when_changing_layer", "0" },
        { "wipe", "0" },
        { "z_hop", "0" },
        { "gcode_comments", "1" },
        { "machine_start_gcode", "" },
        { "machine_end_gcode", "" },
        { "retract_after_outer_wall", enabled ? "1" : "0" },
    });
    const std::string output = slice({ make_cube(10., 10., 1.) }, config);

    const std::string &role_tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    ExtrusionRole role = erNone;
    bool after_outer_wall = false;
    double retraction = 0.;
    size_t transitions = 0;
    GCodeReader parser;
    parser.apply_config(config);
    parser.parse_buffer(output, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        if (line.comment().find(role_tag) == 0)
            role = ExtrusionEntity::string_to_role(line.comment().substr(role_tag.size()));
        if (line.extruding(self) && line.dist_XY(self) > EPSILON) {
            if (role == erExternalPerimeter) {
                after_outer_wall = true;
                retraction = 0.;
            } else if (after_outer_wall) {
                REQUIRE(role == erPerimeter);
                ++transitions;
                CHECK_THAT(retraction, Catch::Matchers::WithinAbs(enabled ? 0.8 : 0., 0.00005));
                after_outer_wall = false;
            }
        } else if (after_outer_wall && line.retracting(self)) {
            retraction -= line.dist_E(self);
        }
    });
    // The 1 mm cube has five 0.2 mm layers, each with one outer wall followed by an inner wall.
    REQUIRE(transitions == 5);
}

// EdgeSlicer keeps it off by default (owner, 2026-11-09); Orca #16982 turns it on.
TEST_CASE("Retract after outer wall is off by default", "[GCode][Retraction]")
{
    const DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    CHECK_FALSE(config.opt_bool("retract_after_outer_wall"));
}

TEST_CASE("Retract after outer wall only invalidates G-code export", "[GCode][Retraction]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "retract_after_outer_wall", "0" },
        { "machine_start_gcode", "" },
        { "machine_end_gcode", "" },
    });
    Print print;
    Model model;
    init_print({ make_cube(10., 10., 1.) }, print, model, config);
    gcode(print);
    REQUIRE(print.objects().front()->is_step_done(posPerimeters));
    REQUIRE(print.is_step_done(psGCodeExport));

    DynamicPrintConfig changed = config;
    changed.set_deserialize_strict({{ "retract_after_outer_wall", "1" }});
    print.apply(model, changed);

    CHECK(print.objects().front()->is_step_done(posPerimeters));
    CHECK(print.objects().front()->is_step_done(posInfill));
    CHECK_FALSE(print.is_step_done(psGCodeExport));
}

// ---------------------------------------------------------------------------------------------------------------
// Z contouring (zaa_enabled) in the G-code: errors the Rust port turned up.

namespace {

// A 30 x 20 mm wedge whose top rises 4 degrees along +X, from 2 mm at x = 0 to 4.1 mm at x = 30.
TriangleMesh contour_wedge()
{
    const double len = 30., wid = 20., z0 = 2., z1 = z0 + len * std::tan(4. * M_PI / 180.);
    indexed_triangle_set its;
    auto V = [&its](double x, double y, double z) {
        its.vertices.emplace_back(stl_vertex(float(x), float(y), float(z)));
        return int(its.vertices.size()) - 1;
    };
    const int b00 = V(0, 0, 0), b10 = V(len, 0, 0), b11 = V(len, wid, 0), b01 = V(0, wid, 0);
    const int t00 = V(0, 0, z0), t10 = V(len, 0, z1), t11 = V(len, wid, z1), t01 = V(0, wid, z0);
    auto F = [&its](int a, int b, int c) { its.indices.emplace_back(stl_triangle_vertex_indices(a, b, c)); };
    F(b00, b11, b10); F(b00, b01, b11); // bottom
    F(t00, t10, t11); F(t00, t11, t01); // sloped top
    F(b00, b10, t10); F(b00, t10, t00); // y = 0
    F(b01, t01, t11); F(b01, t11, b11); // y = wid
    F(b00, t00, t01); F(b00, t01, b01); // x = 0
    F(b10, b11, t11); F(b10, t11, t10); // x = len
    return TriangleMesh(its);
}

std::string slice_contoured_wedge(std::initializer_list<Slic3r::ConfigBase::SetDeserializeItem> extra)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"zaa_enabled", "1"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_loops", "2"},
        {"enable_arc_fitting", "0"},
        {"use_relative_e_distances", "1"},
        {"skirt_loops", "0"},
        {"brim_type", "no_brim"},
        {"slow_down_for_layer_cooling", "0"},
    });
    config.set_deserialize_strict(extra);
    std::string gcode = Slic3r::Test::slice({contour_wedge()}, config);
    // With EDGE_TEST_DUMP_GCODE set to a directory, the G-code is written there for inspection.
    if (const char *dir = std::getenv("EDGE_TEST_DUMP_GCODE"); dir != nullptr && *dir != 0) {
        std::string name = "contour_wedge";
        for (const Slic3r::ConfigBase::SetDeserializeItem &item : extra)
            name += "_" + item.opt_key + "-" + item.opt_value;
        std::ofstream(std::string(dir) + "/" + name + ".gcode", std::ios::binary) << gcode;
    }
    return gcode;
}

// One extruding or wiping move of the G-code (a wipe may move no filament), with the feature it belongs to and the layer's nominal Z.
struct WedgeMove
{
    std::string type;
    double      layer_z, x0, y0, z0, x1, y1, z1, e, f;
    bool        wipe;
};

std::vector<WedgeMove> wedge_moves(const std::string &gcode)
{
    std::vector<WedgeMove> out;
    std::string            type;
    double                 layer_z = 0.;
    bool                   wipe    = false;
    GCodeReader            parser;
    parser.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view raw = line.raw();
        if (raw.rfind(";TYPE:", 0) == 0)
            type = std::string(raw.substr(6));
        else if (raw.rfind(";Z:", 0) == 0)
            layer_z = std::atof(std::string(raw.substr(3)).c_str());
        else if (raw.rfind(";WIPE_START", 0) == 0)
            wipe = true;
        else if (raw.rfind(";WIPE_END", 0) == 0)
            wipe = false;
        if (line.cmd_is("G1") && (line.has_x() || line.has_y()) && (line.has_e() || wipe))
            out.push_back({type, layer_z, self.x(), self.y(), self.z(), line.new_X(self), line.new_Y(self), line.new_Z(self),
                           line.has_e() ? line.e() : 0., line.has_f() ? line.f() : self.f(), wipe});
    });
    return out;
}

bool is_wall(const std::string &type) { return type == "Outer wall" || type == "Inner wall" || type == "Overhang wall"; }

// A move laid off the layer's nominal Z, as only a contoured one is here.
bool contoured(const WedgeMove &m) { return std::abs(m.z1 - m.layer_z) > 0.001 || std::abs(m.z0 - m.layer_z) > 0.001; }

} // namespace

// A scarf seam on a contoured wall was laid twice. _extrude lays a contoured path by its contour before it looks for
// a slope, and the scarf's sloped paths kept the contour of the wall they were cut from, so both the scarf's way up
// and its way down were laid flat along the contour at the wall's full flow. A contoured wall now gets no scarf.
TEST_CASE("Z contouring: a contoured wall gets no scarf seam", "[GCode][ContourZ][Regression]")
{
    const std::vector<WedgeMove> scarf = wedge_moves(slice_contoured_wedge({{"seam_slope_type", "all"}}));
    const std::vector<WedgeMove> plain = wedge_moves(slice_contoured_wedge({{"seam_slope_type", "none"}}));

    // The layers with a contoured wall, found without the scarf (a scarf's way up is laid below the layer's Z too).
    std::set<double> layers;
    for (const WedgeMove &m : plain)
        if (is_wall(m.type) && !m.wipe && m.e > 0. && contoured(m))
            layers.insert(m.layer_z);
    // The walls of each of those layers: filament, and XY length.
    auto walls_of_contoured_layers = [&layers](const std::vector<WedgeMove> &moves) {
        std::map<double, std::pair<double, double>> out;
        for (const WedgeMove &m : moves)
            if (layers.count(m.layer_z) && is_wall(m.type) && !m.wipe && m.e > 0.) {
                out[m.layer_z].first += m.e;
                out[m.layer_z].second += std::hypot(m.x1 - m.x0, m.y1 - m.y0);
            }
        return out;
    };
    const auto with_scarf = walls_of_contoured_layers(scarf);
    const auto without    = walls_of_contoured_layers(plain);
    REQUIRE(with_scarf.size() >= 5);
    REQUIRE(with_scarf.size() == without.size());
    double extra_length = 0.;
    for (const auto &[z, scarfed] : with_scarf) {
        INFO("layer at " << z << ": walls " << scarfed.second << " mm with the scarf asked, " << without.at(z).second << " without");
        extra_length += scarfed.second - without.at(z).second;
        CHECK_THAT(scarfed.first, Catch::Matchers::WithinRel(without.at(z).first, 1e-4));
        CHECK_THAT(scarfed.second, Catch::Matchers::WithinRel(without.at(z).second, 1e-4));
    }
    INFO(with_scarf.size() << " layers with contoured walls, " << extra_length << " mm more wall with the scarf asked");
    CHECK(std::abs(extra_length) < 0.1);

    // The flat walls below the slope keep their scarf: its way up is laid below the layer's Z.
    std::set<double> scarfed_flat_layers;
    for (const WedgeMove &m : scarf)
        if (is_wall(m.type) && !m.wipe && m.e > 0. && !layers.count(m.layer_z) && m.layer_z > 0.3 && m.z1 < m.layer_z - 0.001)
            scarfed_flat_layers.insert(m.layer_z);
    INFO(scarfed_flat_layers.size() << " layers of flat walls with a scarf");
    CHECK(scarfed_flat_layers.size() >= 5);
}

// Ironing's speed was scaled for the local height as if it were a layer: the ratio of the contoured height to
// path.height, which for ironing is the ironing line's own few thousandths of a mm. Ironing's flow is not scaled for
// the height, so its speed is not either: it irons at its own speed.
TEST_CASE("Z contouring: ironing keeps its speed with constant flow speed scaling", "[GCode][ContourZ][Regression]")
{
    const std::vector<WedgeMove> moves =
        wedge_moves(slice_contoured_wedge({{"zaa_speed_scaling", "1"}, {"ironing_type", "top"}, {"ironing_speed", "30"}}));
    size_t ironing = 0, contoured_ironing = 0, off_speed = 0;
    double slowest = DBL_MAX;
    for (const WedgeMove &m : moves)
        if (m.type == "Ironing" && !m.wipe && m.e > 0.) {
            ++ironing;
            if (contoured(m))
                ++contoured_ironing;
            if (std::abs(m.f - 30. * 60.) > 0.5)
                ++off_speed;
            slowest = std::min(slowest, m.f / 60.);
        }
    INFO(ironing << " ironing moves, " << contoured_ironing << " contoured, " << off_speed << " not at 30 mm/s, slowest "
                 << slowest << " mm/s");
    REQUIRE(contoured_ironing > 20);
    CHECK(off_speed == 0);
}

// A wipe went back along a contoured line in X and Y alone, at the height the line ended at: where the line had been
// laid higher, the nozzle ploughed back through it. It now keeps to the line's heights.
TEST_CASE("Z contouring: a wipe over a contoured line keeps to the line's heights", "[GCode][ContourZ][Regression]")
{
    const std::vector<WedgeMove> moves = wedge_moves(slice_contoured_wedge({{"wipe", "1"}, {"wipe_distance", "2"}}));

    // The height of the line laid last before `wipe_start` under the point (x, y), or NaN if none passes there.
    auto line_height = [&moves](size_t wipe_start, double x, double y) {
        double best = std::numeric_limits<double>::quiet_NaN(), best_d = 0.02;
        for (size_t i = wipe_start; i > 0; --i) {
            const WedgeMove &m = moves[i - 1];
            if (m.wipe || m.e <= 0. || m.layer_z != moves[wipe_start].layer_z)
                break; // only the path the wipe follows, back to the last travel
            const Vec2d  a(m.x0, m.y0), b(m.x1, m.y1), p(x, y);
            const double len2 = (b - a).squaredNorm();
            const double t    = len2 > 0. ? std::clamp((p - a).dot(b - a) / len2, 0., 1.) : 0.;
            const double d    = (a + t * (b - a) - p).norm();
            if (d < best_d)
                best_d = d, best = m.z0 + t * (m.z1 - m.z0);
        }
        return best;
    };

    size_t wipes_over_contoured = 0, digging = 0;
    double deepest = 0.;
    for (size_t i = 0; i < moves.size(); ++i) {
        if (!moves[i].wipe || (i > 0 && moves[i - 1].wipe))
            continue;
        // The path before this wipe: was it contoured?
        if (i == 0 || !contoured(moves[i - 1]))
            continue;
        ++wipes_over_contoured;
        double depth = 0.;
        for (size_t j = i; j < moves.size() && moves[j].wipe; ++j) {
            const double z = line_height(i, moves[j].x1, moves[j].y1);
            if (!std::isnan(z))
                depth = std::max(depth, z - moves[j].z1);
        }
        if (depth > 0.001)
            ++digging;
        deepest = std::max(deepest, depth);
    }
    INFO(wipes_over_contoured << " wipes after a contoured line, " << digging << " of them below it, up to " << deepest << " mm");
    REQUIRE(wipes_over_contoured >= 5);
    CHECK(digging == 0);
}

// Printing object by object, the nozzle went from the finished copy to the next at m_max_layer_z,
// the top of the layers without the Z offset, while every layer is printed at print_z + z_offset:
// with an offset above 0 the nozzle was driven down into the copy it had just finished.
TEST_CASE("Between copies printed one by one the nozzle stays above the finished copy with a Z offset", "[GCode][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"skirt_loops",         0},
        {"brim_type",           "no_brim"},
        {"print_sequence",      "by object"},
        {"z_offset",            0.3},
        {"gcode_comments",      1},
        {"machine_start_gcode", ""},
    });
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    const std::string gcode = Test::gcode(print);

    const size_t origin = gcode.find("move to origin position for next object");
    REQUIRE(origin != std::string::npos);
    // Every Z from the first copy's last extrusion to the travel to the next copy.
    double z = 0., last_extrusion_z = -1., lowest_after = DBL_MAX;
    std::istringstream lines(gcode.substr(0, origin));
    for (std::string line; std::getline(lines, line);) {
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("G1", 0) != 0 && code.rfind("G0", 0) != 0)
            continue;
        const auto word = [&code](char axis, double& value) {
            const size_t at = code.find(std::string(" ") + axis);
            if (at == std::string::npos)
                return false;
            value = std::atof(code.c_str() + at + 2);
            return true;
        };
        double value = 0.;
        if (word('Z', value)) {
            z            = value;
            lowest_after = std::min(lowest_after, z);
        }
        double x = 0., e = 0.;
        if ((word('X', x) || word('Y', x)) && word('E', e) && e > 0.) {
            last_extrusion_z = z;
            lowest_after     = DBL_MAX;
        }
    }
    REQUIRE(last_extrusion_z > 0.);
    CHECK(last_extrusion_z == Approx(20.3));
    CHECK(lowest_after >= last_extrusion_z - EPSILON);
}
// Printing by object, the end G-code started at the last object's last layer. When an earlier object is taller,
// an end template that moves in X/Y before it raises Z (the A2L's unloads the filament and runs its trash-bin
// macros first) can hit it. The nozzle now rises above the tallest object before the end G-code.
namespace {

struct EndOfPrint
{
    double last_extrusion_z = -1.;  // Z of the last extrusion
    double top_extrusion_z  = -1.;  // highest Z any extrusion was made at
    double z_at_end_gcode   = -1.;  // Z when the first end-template line comes
    int    z_moves_after    = 0;    // Z moves between the last extrusion and the end template
    int    lift_comments    = 0;
    bool   end_found        = false;
};

const char *const end_lift_comment = "lift above the printed objects before the end G-code";

EndOfPrint end_of_print(const std::string &gcode)
{
    EndOfPrint out;
    double z = 0.;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        if (line.find(end_lift_comment) != std::string::npos)
            ++out.lift_comments;
        if (line.rfind(";FILAMENT_END_MARK", 0) == 0 || line.rfind(";MACHINE_END_MARK", 0) == 0) {
            out.z_at_end_gcode = z;
            out.end_found      = true;
            break;
        }
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("G1", 0) != 0 && code.rfind("G0", 0) != 0)
            continue;
        const auto word = [&code](char axis, double &value) {
            const size_t at = code.find(std::string(" ") + axis);
            if (at == std::string::npos)
                return false;
            value = std::atof(code.c_str() + at + 2);
            return true;
        };
        double value = 0.;
        if (word('Z', value)) {
            z = value;
            ++out.z_moves_after;
        }
        double xy = 0., e = 0.;
        if ((word('X', xy) || word('Y', xy)) && word('E', e) && e > 0.) {
            out.last_extrusion_z = z;
            out.top_extrusion_z  = std::max(out.top_extrusion_z, z);
            out.z_moves_after    = 0;
        }
    }
    return out;
}

DynamicPrintConfig end_lift_config(const std::string &sequence)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"skirt_loops",         0},
        {"brim_type",           "no_brim"},
        {"print_sequence",      sequence},
        {"gcode_comments",      1},
        {"machine_start_gcode", ""},
    });
    config.set_key_value("machine_end_gcode", new ConfigOptionString(";MACHINE_END_MARK\nG1 X0 Y200 F3000\n"));
    config.option<ConfigOptionStrings>("filament_end_gcode")->values = {";FILAMENT_END_MARK\n"};
    return config;
}

EndOfPrint slice_end(std::vector<TriangleMesh> meshes, const DynamicPrintConfig &config, double *margin = nullptr)
{
    Print print;
    Model model;
    init_print(std::move(meshes), print, model, config);
    if (margin != nullptr)
        *margin = std::max(print.config().z_hop.get_at(0), BY_OBJECT_END_LIFT_MARGIN);
    return end_of_print(Test::gcode(print));
}

} // namespace

TEST_CASE("By object, tall object first: the nozzle rises above it before the end G-code", "[GCode][ByObjectEndLift]")
{
    struct Variant { const char *name; std::vector<std::pair<std::string, std::string>> settings; };
    const Variant variant = GENERATE(values<Variant>({
        { "default",               {} },
        { "z offset",              { {"z_offset", "0.3"} } },
        { "no z hop",              { {"z_hop", "0"} } },
        { "z hop above the margin", { {"z_hop", "4.5"} } },
        { "raft",                  { {"raft_layers", "3"} } },
        { "klipper, relative E",   { {"gcode_flavor", "klipper"}, {"use_relative_e_distances", "1"} } },
        { "marlin 2, absolute E",  { {"gcode_flavor", "marlin2"}, {"use_relative_e_distances", "0"} } },
        { "spiral vase",           { {"spiral_mode", "1"} } },
    }));
    CAPTURE(variant.name);
    DynamicPrintConfig config = end_lift_config("by object");
    for (const auto &[key, value] : variant.settings)
        config.set_deserialize_strict(key, value);

    double margin = 0.;
    // Listed, and so printed, tall first: 30 mm, then 10 mm.
    const EndOfPrint end = slice_end({make_cube(20., 20., 30.), make_cube(20., 20., 10.)}, config, &margin);
    REQUIRE(end.end_found);
    REQUIRE(end.top_extrusion_z > 29.);
    // The short object really was last.
    REQUIRE(end.last_extrusion_z < end.top_extrusion_z - 10.);
    // Before the first end-template line, the nozzle is above the tallest object by the margin.
    CHECK(end.z_at_end_gcode == Approx(end.top_extrusion_z + margin).margin(0.001));
    CHECK(end.lift_comments == 1);
}

// The gantry-reach warning was only a validation notice, which the plater hides in the preview, where a plate set to
// "By object" in its own plate settings is looked at after slicing (and the CLI only logged it). It is now also a
// slicing warning of the G-code export step. The plater applies a plate's own settings over the global ones
// (BackgroundSlicingProcess::apply), so a plate-level "By object" reaches Print the same way as a global one.
TEST_CASE("By object: the gantry-reach warning is a slicing warning too, from a global or a plate setting", "[GCode][ByObjectEndLift]")
{
    const auto a2l_like = [](const char *sequence) {
        DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        cfg.set_deserialize_strict({
            {"print_sequence",                   sequence},
            {"printer_structure",                "i3"},
            {"printable_area",                   "0x0,330x0,330x320,0x320"},
            {"printable_height",                 325.},
            {"extruder_clearance_radius",        73.},
            {"extruder_clearance_max_radius",    73.},
            {"extruder_clearance_dist_to_rod",   56.5},
            {"extruder_clearance_height_to_rod", 25.},
            {"extruder_clearance_height_to_lid", 325.},
            {"skirt_loops",                      0},
            {"brim_type",                        "no_brim"},
            {"layer_height",                     0.3},
            {"initial_layer_print_height",       0.3},
            {"machine_start_gcode",              ""},
        });
        cfg.set_key_value("machine_end_gcode", new ConfigOptionString(";MACHINE_END_MARK\n"));
        cfg.option<ConfigOptionStrings>("filament_end_gcode")->values = {";FILAMENT_END_MARK\n"};
        return cfg;
    };
    struct Setting { const char *name; const char *global; const char *plate; bool by_object; };
    const Setting setting = GENERATE(values<Setting>({
        { "global by object",                        "by object", nullptr,     true },
        { "global by layer, plate by object",        "by layer",  "by object", true },
        { "global by object, plate by layer",        "by object", "by layer",  false },
        { "global by layer",                         "by layer",  nullptr,     false },
    }));
    CAPTURE(setting.name);
    DynamicPrintConfig cfg = a2l_like(setting.global);
    if (setting.plate != nullptr) {
        // What BackgroundSlicingProcess::apply does with the plate's own settings.
        DynamicPrintConfig plate;
        plate.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(
                                                  std::string(setting.plate) == "by object" ? PrintSequence::ByObject : PrintSequence::ByLayer));
        cfg.apply(plate);
    }

    // The A2L plate: a 66 mm cylinder, a 39.6 mm cube 44.7 mm behind it, a 16.5 mm cube at the back, in that order.
    Model model;
    const auto add = [&model](const char *name, TriangleMesh mesh, double x, double y) {
        ModelObject *object = model.add_object();
        object->name        = name;
        object->add_volume(std::move(mesh));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(x, y, 0.));
        object->ensure_on_bed();
    };
    add("Cylinder", make_cylinder(33., 66., 2. * PI / 36.), 67.3, 55.5);
    add("Cube", make_cube(39.6, 39.6, 39.6), 260.8, 88.5 + 44.7 + 19.8);
    add("Small cube", make_cube(16.5, 16.5, 16.5), 101.75, 259.75);

    Print print;
    print.apply(model, cfg);
    std::vector<StringObjectException> warnings;
    print.validate(&warnings);
    const std::string gcode = Test::gcode(print);

    const std::string text = "Cylinder is tall and close to an object printed after it.";
    size_t validation = 0;
    for (const StringObjectException &w : warnings)
        if (w.string.find(text) != std::string::npos)
            ++validation;
    size_t slicing = 0;
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
        if (w.message_id == int(PrintStateBase::SlicingByObjectGantryReach)) {
            CHECK(w.level == PrintStateBase::WarningLevel::NON_CRITICAL);
            CHECK(w.message.find(text) != std::string::npos);
            ++slicing;
        }
    const EndOfPrint end = end_of_print(gcode);
    REQUIRE(end.end_found);
    REQUIRE(end.top_extrusion_z > 65.);
    CHECK(validation == (setting.by_object ? 1 : 0));
    CHECK(slicing == (setting.by_object ? 1 : 0));
    // The same effective setting drives the end lift: by object, the end G-code starts above the cylinder; by
    // layer, the last layer is the cylinder's top and nothing moves.
    if (setting.by_object)
        CHECK(end.z_at_end_gcode == Approx(end.top_extrusion_z + std::max(print.config().z_hop.get_at(0), BY_OBJECT_END_LIFT_MARGIN)).margin(0.001));
    else
        CHECK(end.z_at_end_gcode == Approx(end.top_extrusion_z));
}

TEST_CASE("By object, nothing taller printed before the last object: the end of the print is unchanged", "[GCode][ByObjectEndLift]")
{
    SECTION("short first, tall last") {
        const EndOfPrint end = slice_end({make_cube(20., 20., 10.), make_cube(20., 20., 30.)}, end_lift_config("by object"));
        REQUIRE(end.end_found);
        REQUIRE(end.last_extrusion_z == Approx(end.top_extrusion_z));
        CHECK(end.lift_comments == 0);
        CHECK(end.z_moves_after == 0);
        CHECK(end.z_at_end_gcode == Approx(end.last_extrusion_z));
    }
    SECTION("a single object") {
        const EndOfPrint end = slice_end({make_cube(20., 20., 30.)}, end_lift_config("by object"));
        REQUIRE(end.end_found);
        CHECK(end.lift_comments == 0);
        CHECK(end.z_moves_after == 0);
    }
    SECTION("two copies of the same height") {
        const EndOfPrint end = slice_end({make_cube(20., 20., 30.), make_cube(20., 20., 30.)}, end_lift_config("by object"));
        REQUIRE(end.end_found);
        CHECK(end.lift_comments == 0);
        CHECK(end.z_moves_after == 0);
    }
    SECTION("by layer, tall object first") {
        const EndOfPrint end = slice_end({make_cube(20., 20., 30.), make_cube(20., 20., 10.)}, end_lift_config("by layer"));
        REQUIRE(end.end_found);
        REQUIRE(end.last_extrusion_z == Approx(end.top_extrusion_z));
        CHECK(end.lift_comments == 0);
        CHECK(end.z_moves_after == 0);
    }
}

TEST_CASE("By object: the end lift stops at the printable height", "[GCode][ByObjectEndLift]")
{
    DynamicPrintConfig config = end_lift_config("by object");
    config.set_deserialize_strict({{"printable_height", 31.5}, {"z_hop", 0.4}});
    const EndOfPrint end = slice_end({make_cube(20., 20., 30.), make_cube(20., 20., 10.)}, config);
    REQUIRE(end.end_found);
    REQUIRE(end.top_extrusion_z == Approx(30.).margin(0.01));
    CHECK(end.z_at_end_gcode == Approx(31.5));
    CHECK(end.lift_comments == 1);
}

namespace {

// An A2L user's plate (2026-12-13), as boxes with smaller footprints at the same gap: the front object 59.6 mm tall,
// printed first, and the back object, whose last layer is 58.76 mm (0.84 mm lower), 85.6 mm behind it in Y. With 0.4 mm above the tallest top the end G-code
// started at Z 60.0 and the A2L touched the front object during its end macros.
const char *const a2l_change_mark = ";A2L_CHANGE_MARK";

DynamicPrintConfig a2l_user_plate_config(bool two_filaments)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    if (two_filaments) {
        // One nozzle fed by the AMS, as on the A2L.
        cfg.set_num_filaments(2);
        cfg.set_deserialize_strict({{"single_extruder_multi_material", "1"}, {"filament_map", "1,1"}});
    }
    cfg.set_deserialize_strict({
        {"print_sequence",                   "by object"},
        {"printer_structure",                "i3"},
        {"printable_area",                   "0x0,330x0,330x320,0x320"},
        {"printable_height",                 325.},
        {"extruder_clearance_radius",        73.},
        {"extruder_clearance_max_radius",    73.},
        {"extruder_clearance_dist_to_rod",   56.5},
        {"extruder_clearance_height_to_rod", 25.},
        {"extruder_clearance_height_to_lid", 325.},
        {"skirt_loops",                      0},
        {"brim_type",                        "no_brim"},
        {"enable_prime_tower",               0},
        {"layer_height",                     0.12},
        {"initial_layer_print_height",       0.2},
        {"sparse_infill_density",            "5%"},
        {"gcode_comments",                   1},
        {"use_relative_e_distances",         0},
        {"machine_start_gcode",              ""},
    });
    for (double &v : cfg.option<ConfigOptionFloats>("z_hop")->values)
        v = 0.4;
    cfg.set_key_value("machine_end_gcode", new ConfigOptionString(";MACHINE_END_MARK\nG1 X0 Y295 F3000\n"));
    // Empty: a filament end G-code is also written at the change between the objects.
    for (std::string &v : cfg.option<ConfigOptionStrings>("filament_end_gcode")->values)
        v.clear();
    // What the A2L's filament change does with Z: up to max_layer_z + 3 before its cutter moves, and stay there.
    cfg.set_key_value("change_filament_gcode",
                      new ConfigOptionString(std::string(a2l_change_mark) + "\nG1 Z{max_layer_z + 3.0} F1200\nT[next_extruder]\n"));
    return cfg;
}

void add_box(Model &model, const char *name, double x, double y, double sx, double sy, double sz, int extruder)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(TriangleMesh(its_make_cube(sx, sy, sz)));
    object->config.set("extruder", extruder);
    object->volumes.front()->config.set("extruder", extruder);
    object->add_instance()->set_offset(Vec3d(x, y, 0.));
    object->ensure_on_bed();
}

} // namespace

TEST_CASE("By object, an A2L user's plate: the end G-code starts 3 mm above the tallest object", "[GCode][ByObjectEndLift]")
{
    const bool two_filaments = GENERATE(false, true);
    CAPTURE(two_filaments);
    const DynamicPrintConfig cfg = a2l_user_plate_config(two_filaments);
    Model model;
    add_box(model, "front", 113., 96.7, 20., 20., 59.6, 1);
    add_box(model, "back", 167., 202.3, 20., 20., 58.8, two_filaments ? 2 : 1);
    Print print;
    print.apply(model, cfg);
    std::vector<StringObjectException> warnings;
    const StringObjectException error = print.validate(&warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());
    print.set_status_silent();
    const std::string gcode = Test::gcode(print);

    const EndOfPrint end = end_of_print(gcode);
    REQUIRE(end.end_found);
    // The user's numbers: the front top at 59.6, the back object's last layer at 58.76.
    REQUIRE(end.top_extrusion_z == Approx(59.6).margin(0.001));
    REQUIRE(end.last_extrusion_z == Approx(58.76).margin(0.001));
    CHECK(end.lift_comments == 1);
    CHECK(end.z_at_end_gcode == Approx(59.6 + BY_OBJECT_END_LIFT_MARGIN).margin(0.001));

    // No gantry warning: the objects are further apart in Y than the rod's reach.
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
        CHECK(w.message_id != int(PrintStateBase::SlicingByObjectGantryReach));

    if (two_filaments) {
        // Between the objects the change template leaves the head at 59.6 + 3 while the writer still has the X/Y of the
        // front object's last layer. Nothing goes down before the head travels away from it (it used to go down to
        // 59.6, the front object's top, there).
        // On a line of its own: the config block at the top of the file names it too.
        // The last one: the first is the change to the first filament at the start.
        const size_t at = gcode.rfind("\n" + std::string(a2l_change_mark) + "\n");
        REQUIRE(at != std::string::npos);
        std::istringstream lines(gcode.substr(at));
        double lowest_z = DBL_MAX;
        bool   moved_xy = false;
        for (std::string line; !moved_xy && std::getline(lines, line);) {
            const std::string code = line.substr(0, line.find(';'));
            if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
                continue;
            if (code.find(" X") != std::string::npos || code.find(" Y") != std::string::npos) {
                moved_xy = true;
            }
            const size_t z_at = code.find(" Z");
            if (z_at != std::string::npos)
                lowest_z = std::min(lowest_z, std::atof(code.c_str() + z_at + 2));
        }
        REQUIRE(moved_xy);
        REQUIRE(lowest_z < DBL_MAX);
        CHECK(lowest_z >= 59.6 + 3. - 0.001);
    }
}

// custom_gcode_changes_tool read the tool number from one character into the tool change prefix,
// so with a prefix longer than "T" (the manual change's "; MANUAL_TOOL_CHANGE T", MakerWare's
// "M135 T", Sailfish's "M108 T") a change the template already made was never seen, and the
// writer's own command was added after it: every manual change was said twice.
TEST_CASE("A tool change the change G-code makes with a long prefix is not written again", "[GCode][Regression]")
{
    const auto count = [](const std::string& text, const std::string& what) {
        size_t n = 0;
        for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1))
            ++n;
        return n;
    };
    const auto sliced = [](const std::string& change_filament_gcode) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
        config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
        config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
        config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
        config.option<ConfigOptionBool>("manual_filament_change")->value         = true;
        config.set_key_value("change_filament_gcode", new ConfigOptionString(change_filament_gcode));
        config.set_deserialize_strict({
            {"skirt_loops",         0},
            {"brim_type",           "no_brim"},
            {"print_sequence",      "by object"},
            {"machine_start_gcode", ""},
        });
        Print print;
        Model model;
        init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
        model.objects[1]->volumes.front()->config.set("extruder", 2);
        print.apply(model, config);
        // The moves alone: the settings listed at the end hold the template's text too.
        const std::string gcode = Test::gcode(print);
        return gcode.substr(0, gcode.find("; EXECUTABLE_BLOCK_END"));
    };

    SECTION("the change G-code names the change itself") {
        const std::string gcode = sliced("; change by hand\n; MANUAL_TOOL_CHANGE T[next_extruder]\n");
        REQUIRE(count(gcode, "; change by hand") > 0);
        CHECK(count(gcode, "; MANUAL_TOOL_CHANGE T1") == count(gcode, "; change by hand"));
    }
    SECTION("the change G-code does not: the writer names it once") {
        const std::string gcode = sliced("; change by hand\n");
        REQUIRE(count(gcode, "; change by hand") > 0);
        CHECK(count(gcode, "; MANUAL_TOOL_CHANGE T1") == count(gcode, "; change by hand"));
    }
}

// Orca #17681: the layer count took every sliced layer, also one that prints nothing and so changes no layer.
TEST_CASE("The layer count leaves out layers that print nothing", "[GCode][Regression]")
{
    const std::string sequence = GENERATE(as<std::string>{}, "by layer", "by object");
    CAPTURE(sequence);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"print_sequence", sequence},
                                   {"layer_height", "0.2"},
                                   {"initial_layer_print_height", "0.2"},
                                   {"wall_generator", "classic"},
                                   {"detect_thin_wall", "0"},
                                   {"extruder_clearance_radius", "20"},
                                   {"machine_start_gcode", ";TOTAL_LAYERS=[total_layer_count]\n"}});
    Print print;
    Model model;
    // The top layer of each 10 mm cone slices to a circle 0.2 mm wide, too narrow for a wall, so it prints nothing.
    Slic3r::Test::init_print({make_cone(10., 10.), make_cone(10., 10.)}, print, model, config);
    const std::string gcode = Slic3r::Test::gcode(print);

    long layer_changes = 0;
    long placeholder   = -1;
    long trailer       = -1;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(";LAYER_CHANGE", 0) == 0)
            ++layer_changes;
        else if (line.rfind(";TOTAL_LAYERS=", 0) == 0)
            placeholder = std::stol(line.substr(14));
        else if (line.rfind("; total layers count = ", 0) == 0)
            trailer = std::stol(line.substr(23));
    }
    const long object_layers = long(print.objects().front()->layer_count()) * (sequence == "by object" ? 2 : 1);
    REQUIRE(layer_changes > 0);
    REQUIRE(layer_changes < object_layers);
    CHECK(placeholder == layer_changes);
    CHECK(trailer == layer_changes);
}

// Orca #17681: nothing reads the marker that Bambu Studio's cooling buffer took out again.
TEST_CASE("Layer changes leave no fan speed marker in the G-code", "[GCode][Regression]")
{
    const std::string gcode = Test::slice({TestMesh::cube_20x20x20}, DynamicPrintConfig::full_print_config());
    CHECK(gcode.find("_SET_FAN_SPEED_CHANGING_LAYER") == std::string::npos);
}
