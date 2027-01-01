// Calibration G-code ported from OrcaSlicer 6A-7b (#14440 PA line, #14759 PA tower). Calibration projects only;
// a print with no calibration is untouched (the shared G-code gate covers that).
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/calib.hpp"
#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

std::vector<std::string> lines_starting_with(const std::string &gcode, const std::string &prefix)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line))
        if (line.rfind(prefix, 0) == 0)
            out.push_back(line);
    return out;
}

std::string slice_cube(const DynamicPrintConfig &config, const Calib_Params *calib)
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    if (calib != nullptr)
        print.set_calib_params(*calib);
    return gcode(print);
}

DynamicPrintConfig klipper_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"gcode_flavor", "klipper"}, {"skirt_loops", "0"}, {"brim_type", "no_brim"},
                                   {"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"}, {"exclude_object", "1"}});
    return config;
}

double advance_of(const std::string &line)
{
    const std::string key = "ADVANCE=";
    return std::stod(line.substr(line.find(key) + key.size()));
}

struct Move
{
    double feedrate; // mm/min
    double e_per_mm;
};

// Extruding moves under a ";TYPE:<type>" tag: only the first one after each tag, or all of them. The PA line test prints
// no object, so its fast segments are the first move after each ";TYPE:Outer wall" and the box under its numbers is
// all of ";TYPE:Bottom surface".
std::vector<Move> extrusions_of_type(const std::string &gcode, const std::string &type, bool first_only)
{
    const std::string  tag = ";TYPE:" + type;
    std::vector<Move>  out;
    std::istringstream lines(gcode);
    std::string        line;
    bool               relative = false;
    bool               armed    = false;
    double             x = 0., y = 0., e = 0., f = 0.;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TYPE:", 0) == 0) {
            armed = line == tag;
            continue;
        }
        if (line.rfind("M83", 0) == 0)
            relative = true;
        else if (line.rfind("M82", 0) == 0)
            relative = false;
        const bool is_move = line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0;
        if (!is_move && line.rfind("G92 ", 0) != 0)
            continue;

        std::istringstream words(line.substr(0, line.find(';')));
        std::string        word;
        words >> word; // the command
        double nx = x, ny = y, ev = 0.;
        bool   has_e = false;
        while (words >> word) {
            const double v = std::stod(word.substr(1));
            switch (word[0]) {
            case 'X': nx = v; break;
            case 'Y': ny = v; break;
            case 'E': ev = v; has_e = true; break;
            case 'F': f = v; break;
            default: break;
            }
        }
        if (!is_move) { // G92
            if (has_e)
                e = ev;
            continue;
        }
        const double length = std::hypot(nx - x, ny - y);
        if (has_e && armed && length > 0.) {
            out.push_back({f, (relative ? ev : ev - e) / length});
            armed = !first_only;
        }
        if (has_e)
            e = relative ? e + ev : ev;
        x = nx;
        y = ny;
    }
    return out;
}

} // namespace

TEST_CASE("The PA tower steps pressure advance in equal bands from start to end", "[Calib][PressureAdvance][Slice]")
{
    // Orca #14759: the value came from print_z in millimetres (start + int(z) * step), so a 20 mm cube with
    // 0..0.02 in 0.002 steps went up to 0.04; it is now spread over the layers and ends at `end`.
    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Tower;
    params.start = 0.0;
    params.end   = 0.02;
    params.step  = 0.002;
    const std::vector<std::string> lines = lines_starting_with(slice_cube(klipper_config(), &params), "SET_PRESSURE_ADVANCE");
    REQUIRE(lines.size() >= 100); // one per layer

    std::set<double> values;
    double           last = -1.;
    for (const std::string &line : lines) {
        const double pa = advance_of(line);
        CHECK(pa >= last - 1e-9);
        last = pa;
        values.insert(std::round(pa * 10000.) / 10000.);
    }
    CHECK(advance_of(lines.front()) == Approx(0.0));
    CHECK(advance_of(lines.back()) == Approx(0.02));
    CHECK(values.size() == 11);
    // Orca #18413: a ';' glued to ADVANCE= is parsed as 0 on Anycubic Klipper.
    for (const std::string &line : lines) {
        const size_t semi = line.find(';');
        REQUIRE(semi != std::string::npos);
        REQUIRE(semi > 0);
        CHECK(line[semi - 1] == ' ');
        CHECK(line.find(" ; Override pressure advance value") != std::string::npos);
    }
}

TEST_CASE("Klipper PA line calibration keeps a space before the SET_PRESSURE_ADVANCE comment", "[Calib][PressureAdvance][Slice]")
{
    // Orca #18413. The PA line test is where the glued comment first showed up as a silent PA of 0.
    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Line;
    params.start = 0.0;
    params.end   = 0.04;
    params.step  = 0.002;
    const std::vector<std::string> lines = lines_starting_with(slice_cube(klipper_config(), &params), "SET_PRESSURE_ADVANCE");
    REQUIRE_FALSE(lines.empty());
    bool saw_004 = false;
    for (const std::string &line : lines) {
        const size_t semi = line.find(';');
        REQUIRE(semi != std::string::npos);
        REQUIRE(semi > 0);
        CHECK(line[semi - 1] == ' ');
        CHECK(line.find("0.04;") == std::string::npos);
        if (line.find("SET_PRESSURE_ADVANCE ADVANCE=0.04 ; Override pressure advance value") != std::string::npos)
            saw_004 = true;
    }
    CHECK(saw_004);
}

TEST_CASE("The PA line calibration defines no exclude-object area", "[Calib][PressureAdvance][Slice]")
{
    // Orca #14440: the PA line test is a single pattern; Klipper got a bed-sized EXCLUDE_OBJECT_DEFINE for it.
    const DynamicPrintConfig config = klipper_config();
    CHECK_FALSE(lines_starting_with(slice_cube(config, nullptr), "EXCLUDE_OBJECT_DEFINE").empty());

    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Line;
    params.start = 0.0;
    params.end   = 0.04;
    params.step  = 0.002;
    const std::string g = slice_cube(config, &params);
    CHECK(lines_starting_with(g, "EXCLUDE_OBJECT_DEFINE").empty());
    // The pattern's fast segments are labelled as outer wall for the preview.
    CHECK_FALSE(lines_starting_with(g, ";TYPE:Custom").empty());
    CHECK_FALSE(lines_starting_with(g, ";TYPE:Outer wall").empty());
}

TEST_CASE("The PA line test prints with the speed and extrusion of the filament assigned to it", "[Calib][PressureAdvance][Slice]")
{
    // Orca #16882. Filament 1: 1.75 mm, flow ratio 1, up to 21 mm3/s. Filament 2: 2.85 mm, flow ratio 0.9, up to
    // 4 mm3/s, so its volumetric limit caps the fast lines well below filament 1's.
    for (const int filament : {1, 2}) {
        for (const bool print_numbers : {false, true}) {
            CAPTURE(filament, print_numbers);
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_num_extruders(2);
            config.set_num_filaments(2);
            config.set_deserialize_strict({
                {"nozzle_diameter",              "0.4,0.4"},
                {"single_extruder_multi_material", "1"},
                {"filament_diameter",            "1.75,2.85"},
                {"filament_flow_ratio",          "1,0.9"},
                {"filament_max_volumetric_speed", "21,4"},
                {"print_flow_ratio",             "1"},
                {"outer_wall_speed",             "200"},
                {"initial_layer_print_height",   "0.2"},
                {"layer_height",                 "0.2"},
                {"enable_prime_tower",           "0"},
                {"skirt_loops",                  "0"},
                {"brim_type",                    "no_brim"},
                {"wall_filament",                std::to_string(filament)},
                {"sparse_infill_filament",       std::to_string(filament)},
                {"solid_infill_filament",        std::to_string(filament)},
            });
            config.option<ConfigOptionStrings>("filament_colour")->values = {"#FF0000", "#00FF00"};

            Calib_Params params;
            params.mode          = CalibMode::Calib_PA_Line;
            params.start         = 0.;
            params.end           = 0.02;
            params.step          = 0.002;
            params.print_numbers = print_numbers;
            const std::string       g        = slice_cube(config, &params);
            const std::vector<Move> segments = extrusions_of_type(g, "Outer wall", true);
            REQUIRE_FALSE(segments.empty());
            // The box under the numbers is drawn with the same line width and height as the PA lines.
            const std::vector<Move> box = extrusions_of_type(g, "Bottom surface", false);
            CHECK(box.empty() != print_numbers);

            // The test prints 1.5 nozzle-wide lines on the 0.2 mm first layer (CalibPressureAdvanceLine).
            const size_t idx        = size_t(filament - 1);
            const double mm3_per_mm = Flow(0.4 * 1.5, 0.2, 0.4).mm3_per_mm();
            const double max_vol    = config.option<ConfigOptionFloats>("filament_max_volumetric_speed")->get_at(idx);
            const double diameter   = config.option<ConfigOptionFloats>("filament_diameter")->get_at(idx);
            const double flow_ratio = config.option<ConfigOptionFloats>("filament_flow_ratio")->get_at(idx);
            // Fast lines run at the outer wall speed (at least 100 mm/s), capped by the filament's volumetric speed.
            const double fast_speed = std::floor(std::min(std::max(100., 200.), max_vol / mm3_per_mm));
            const double e_per_mm   = mm3_per_mm * flow_ratio / (PI * diameter * diameter / 4.);
            for (const Move &move : segments) {
                CHECK(move.feedrate == Approx(fast_speed * 60.).margin(1.));
                CHECK(move.e_per_mm == Approx(e_per_mm).epsilon(0.005));
            }
            for (const Move &move : box)
                CHECK(move.e_per_mm == Approx(e_per_mm).epsilon(0.005));
        }
    }
}

namespace {

std::string read_source_file(const boost::filesystem::path &relative)
{
    const boost::filesystem::path path = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / relative;
    boost::nowide::ifstream       in(path.string());
    REQUIRE(in.good());
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string source_window(const std::string &src, const std::string &signature, size_t length)
{
    const size_t pos = src.find(signature);
    REQUIRE(pos != std::string::npos);
    return src.substr(pos, length);
}

DynamicPrintConfig flow_calib_like_config(int fill_multiline)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"sparse_infill_pattern", "rectilinear"},
                                   {"sparse_infill_density", "35%"},
                                   {"fill_multiline", fill_multiline},
                                   {"wall_loops", 1},
                                   {"top_shell_layers", 0},
                                   {"bottom_shell_layers", 0},
                                   {"top_shell_thickness", 0},
                                   {"bottom_shell_thickness", 0},
                                   {"layer_height", 0.2},
                                   {"initial_layer_print_height", 0.2},
                                   {"skirt_loops", 0},
                                   {"brim_type", "no_brim"},
                                   {"infill_direction", 45}});
    return config;
}

size_t sparse_infill_polylines(const DynamicPrintConfig &config, bool object_forces_single_line)
{
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    if (object_forces_single_line) {
        model.objects.front()->config.set_key_value("fill_multiline", new ConfigOptionInt(1));
        print.apply(model, config);
    }
    print.process();

    size_t count = 0;
    for (const Layer *layer : print.objects().front()->layers())
        for (const LayerRegion *region : layer->regions()) {
            Polylines printed;
            for (const ExtrusionEntity *entity : region->fills.flatten().entities)
                if (entity->role() == erInternalInfill)
                    entity->collect_polylines(printed);
            count += printed.size();
        }
    return count;
}

} // namespace

TEST_CASE("Flow rate calibration paths force a single infill line", "[Calib][FlowRate]")
{
    // Orca #18611: the Calibration menu and the Bambu wizard both pin fill_multiline on each object.
    const std::string plater = source_window(read_source_file("src/slic3r/GUI/Plater.cpp"),
                                             "void adjust_settings_for_flowrate_calib(", 6000);
    const std::string wizard = source_window(read_source_file("src/slic3r/Utils/CalibUtils.cpp"),
                                             "bool CalibUtils::calib_flowrate(", 6000);
    CHECK(plater.find("set_key_value(\"fill_multiline\", new ConfigOptionInt(1))") != std::string::npos);
    CHECK(wizard.find("set_key_value(\"fill_multiline\", new ConfigOptionInt(1))") != std::string::npos);
}

TEST_CASE("Object fill_multiline 1 keeps flow-rate calibration sparse infill single-line", "[Calib][FlowRate][Slice]")
{
    // The GUI calibration path is not linked into fff_print_tests. This slices the same object override
    // those paths write: process Fill Multiline 3, object fill_multiline 1, matching a process of 1.
    const size_t process_three     = sparse_infill_polylines(flow_calib_like_config(3), false);
    const size_t process_one       = sparse_infill_polylines(flow_calib_like_config(1), false);
    const size_t object_override   = sparse_infill_polylines(flow_calib_like_config(3), true);
    REQUIRE(process_one > 0);
    CHECK(process_three > process_one);
    CHECK(object_override == process_one);
}

namespace {

DynamicPrintConfig klipper_pa_pattern_slice_config(bool relative_e)
{
    DynamicPrintConfig config = klipper_config();
    config.set_deserialize_strict({
        {"default_acceleration", 0},
        {"inner_wall_acceleration", 0},
        {"outer_wall_acceleration", 2000},
        {"emit_machine_limits_to_gcode", false},
        {"accel_to_decel_enable", false},
        {"use_relative_e_distances", relative_e},
        {"machine_max_acceleration_x", 5000},
        {"machine_max_acceleration_y", 5000},
        {"machine_max_acceleration_extruding", 5000},
        {"gcode_comments", true},
        {"print_sequence", "by layer"},
    });
    return config;
}

int accel_from_limit_line(const std::string &line)
{
    const std::string key = "ACCEL=";
    const auto        pos = line.find(key);
    if (pos == std::string::npos)
        return -1;
    return std::stoi(line.substr(pos + key.size()));
}

std::string gcode_command(std::string line)
{
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    const auto comment = line.find(';');
    if (comment != std::string::npos)
        line.resize(comment);
    return line;
}

// Pattern walls are XY extrusion moves. The sliced test enables gcode_comments, but the custom
// pattern is generated before export copies that flag into GCodeWriter::full_gcode_comment, so
// "Print pattern wall" is not a reliable marker.
bool is_xy_extrusion_move(const std::string &line)
{
    const std::string code = gcode_command(line);
    if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
        return false;
    bool               has_xy = false;
    bool               has_e  = false;
    std::istringstream words(code);
    std::string        word;
    words >> word;
    while (words >> word) {
        if (word.empty())
            continue;
        if (word[0] == 'X' || word[0] == 'Y')
            has_xy = true;
        else if (word[0] == 'E')
            has_e = true;
    }
    return has_xy && has_e;
}

std::vector<std::vector<int>> sliced_pattern_wall_accels(const std::string &gcode)
{
    struct PatternScan
    {
        int                              last_accel_line = -1;
        std::vector<std::pair<int, int>> extrusions;
    };

    std::vector<PatternScan> scans;
    int                      current    = 0;
    int                      line_no    = 0;
    bool                     in_pattern = false;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        ++line_no;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.find("; start pressure advance pattern for layer") != std::string::npos) {
            scans.emplace_back();
            in_pattern = true;
        }
        if (line.find("SET_VELOCITY_LIMIT ACCEL=") != std::string::npos) {
            current = accel_from_limit_line(line);
            if (in_pattern && !scans.empty())
                scans.back().last_accel_line = line_no;
        }
        if (in_pattern && is_xy_extrusion_move(line)) {
            REQUIRE_FALSE(scans.empty());
            scans.back().extrusions.emplace_back(line_no, current);
        }
        if (line.find("; end pressure advance pattern for layer") != std::string::npos)
            in_pattern = false;
    }

    std::vector<std::vector<int>> patterns;
    for (const PatternScan &scan : scans) {
        std::vector<int> walls;
        for (const auto &extrusion : scan.extrusions) {
            if (scan.last_accel_line < 0 || extrusion.first > scan.last_accel_line)
                walls.push_back(extrusion.second);
        }
        patterns.push_back(std::move(walls));
    }
    return patterns;
}

std::string slice_two_klipper_pa_patterns(bool reverse_order, bool relative_e)
{
    DynamicPrintConfig config = klipper_pa_pattern_slice_config(relative_e);
    Print              print;
    Model              model;
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[0]->config.set_key_value("outer_wall_acceleration", new ConfigOptionFloats{2000.});
    model.objects[1]->config.set_key_value("outer_wall_acceleration", new ConfigOptionFloats{8000.});

    Calib_Params params;
    params.mode  = CalibMode::Calib_PA_Pattern;
    params.start = 0.0;
    params.end   = 0.02;
    params.step  = 0.01;

    const int   first_idx  = reverse_order ? 1 : 0;
    const int   second_idx = reverse_order ? 0 : 1;
    const Vec3d origin(0., 0., 0.);
    CalibPressureAdvancePattern pattern(params, config, false, *model.objects.front(), origin);
    CustomGCode::Info           merged = pattern.generate_custom_gcodes(config, false, *model.objects[first_idx], origin);
    const CustomGCode::Info     second = pattern.generate_custom_gcodes(config, false, *model.objects[second_idx], origin);
    REQUIRE(merged.gcodes.size() == second.gcodes.size());
    for (size_t i = 0; i < merged.gcodes.size(); ++i)
        merged.gcodes[i].extra += second.gcodes[i].extra;
    model.plates_custom_gcodes[0] = merged;
    print.apply(model, config);
    print.set_calib_params(params);
    return gcode(print);
}

} // namespace

TEST_CASE("Sliced Klipper PA patterns keep machine-limited acceleration in both orders", "[Calib][PressureAdvance][Slice]")
{
    const bool relative_e    = GENERATE(false, true);
    const bool reverse_order = GENERATE(false, true);
    CAPTURE(relative_e, reverse_order);

    const std::string gcode_out = slice_two_klipper_pa_patterns(reverse_order, relative_e);
    const auto        patterns  = sliced_pattern_wall_accels(gcode_out);
    REQUIRE(patterns.size() == 8); // 4 pattern layers, two patterns each

    const int first_acc  = reverse_order ? 5000 : 2000;
    const int second_acc = reverse_order ? 2000 : 5000;
    // Layer 0 has no trick line. Later layers print two patterns, each with its own walls.
    for (size_t layer = 1; layer < 4; ++layer) {
        CAPTURE(layer);
        const auto &first  = patterns[layer * 2];
        const auto &second = patterns[layer * 2 + 1];
        REQUIRE_FALSE(first.empty());
        REQUIRE_FALSE(second.empty());
        for (const int wall_accel : first)
            CHECK(wall_accel == first_acc);
        for (const int wall_accel : second)
            CHECK(wall_accel == second_acc);
    }
}

TEST_CASE("Non-calibration Klipper G-code keeps the process acceleration", "[Calib][Slice]")
{
    DynamicPrintConfig config = klipper_config();
    config.set_deserialize_strict({
        {"default_acceleration", 1500},
        {"inner_wall_acceleration", 1500},
        {"outer_wall_acceleration", 1500},
        {"emit_machine_limits_to_gcode", false},
        {"accel_to_decel_enable", false},
        {"machine_max_acceleration_x", 5000},
        {"machine_max_acceleration_y", 5000},
        {"machine_max_acceleration_extruding", 5000},
        {"gcode_comments", true},
    });
    const std::string g = slice_cube(config, nullptr);
    CHECK(g.find("pressure advance pattern") == std::string::npos);
    CHECK(g.find("Accel/flow trick line") == std::string::npos);
    CHECK(g.find("Print pattern wall") == std::string::npos);
    CHECK(g.find("SET_VELOCITY_LIMIT ACCEL=1\n") == std::string::npos);
    CHECK(g.find("SET_VELOCITY_LIMIT ACCEL=1 ") == std::string::npos);
    CHECK(g.find("SET_VELOCITY_LIMIT ACCEL=1500") != std::string::npos);
}
