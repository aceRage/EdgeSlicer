// EdgeSlicer print modes (Sovol M1D: tool 0 the left nozzle, tools 1-6 the right nozzle's filament slots). Single prints
// everything with one tool, Copy and Mirror print with filament 1 on the left nozzle while the firmware's COPY_PRINT /
// MIRROR_PRINT macro makes the right nozzle print a copy. Only a printer with print_mode_support uses them.
#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PrintMode.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// The start and end G-code of the Sovol M1D presets (resources/profiles/Sovol/machine/Sovol M1D 0.4 nozzle.json).
const char *PmStartGcode =
    "M140 S[bed_temperature_initial_layer_single]\nM190 S[bed_temperature_initial_layer_single]\nG28\nSTART_PRINT\nM400\n"
    "; PRINT_MODE: {print_mode_name}\n; SELECTED_EXTRUDER: {print_mode_extruder}\n"
    "{if print_mode_name == \"SINGLE\"}{if print_mode_extruder != 0}M104 T0 S0\nM106 S0\n{endif}"
    "M104 T{print_mode_extruder} S{print_mode_temperature_initial_layer}\nM109 T{print_mode_extruder} S{print_mode_temperature_initial_layer}\n"
    "T{print_mode_extruder}\nM400\n"
    "{elsif print_mode_name == \"COPY\" or print_mode_name == \"MIRROR\"}T0\nM104 T0 S{nozzle_temperature_initial_layer[0]}\n"
    "M104 T{print_mode_extruder} S{print_mode_temperature_initial_layer}\nM109 T{print_mode_extruder} S{print_mode_temperature_initial_layer}\n"
    "M109 T0 S{nozzle_temperature_initial_layer[0]}\nT{print_mode_extruder}\n{print_mode_name}_PRINT\nM400\n"
    "{else}M400\nM109 S{nozzle_temperature_initial_layer[initial_tool]} T{initial_tool}\n{endif}";
const char *PmEndGcode =
    "END_PRINT\n\n\n; Selected extruder: T{print_mode_extruder}\n; print_mode = {if print_mode_name == \"SINGLE\"}SINGLE_NOZZLE_PRINT"
    "{elsif print_mode_name == \"COPY\"}COPY_PRINT{elsif print_mode_name == \"MIRROR\"}MIRROR_PRINT{else}MULTI_NOZZLE_PRINT{endif}\n";

std::vector<std::string> pm_lines(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (! line.empty() && line.back() == '\r')
            line.pop_back();
        out.push_back(line);
    }
    return out;
}

// A seven-tool M1D-like toolchanger: 220 C on the first layer, 215 C after it, the part fan at 50 % from layer 2.
// tower: enable_prime_tower as the process asks it (the forced modes turn it off).
DynamicPrintConfig pm_config(bool support, const char *mode, int tool, size_t filaments = 7, bool tower = true)
{
    const size_t       tools  = 7;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(unsigned(tools));
    config.set_num_filaments(unsigned(filaments));
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(filaments, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(tools, 0.4);
    std::vector<std::string> colours;
    for (size_t i = 0; i < filaments; ++ i)
        colours.push_back(i % 2 ? "#0000FF" : "#FF0000");
    config.option<ConfigOptionStrings>("filament_colour")->values            = colours;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = tower;
    config.option<ConfigOptionStrings>("tool_part_fan_name")->values = { "fan0", "fan1", "fan1", "fan1", "fan1", "fan1", "fan1" };
    auto per_filament = [filaments](const char *value) {
        std::string out;
        for (size_t i = 0; i < filaments; ++ i)
            out += (i ? "," : "") + std::string(value);
        return out;
    };
    config.set_deserialize_strict({
        {"gcode_flavor", "klipper"},
        {"printable_area", "0x0,360x0,360x300,0x300"},
        {"bed_exclude_area", "0x0"},
        {"print_mode_support", support ? "1" : "0"},
        {"print_mode_copy_exclude_area", "178x0,360x0,360x300,178x300,178x0"},
        {"print_mode_mirror_exclude_area", "138x0,360x0,360x300,138x300,138x0"},
        {"print_mode", mode},
        {"print_mode_tool", tool},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_loops", 1},
        {"top_shell_layers", 0},
        {"bottom_shell_layers", 0},
        {"sparse_infill_density", "0%"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"nozzle_temperature_initial_layer", per_filament("220")},
        {"nozzle_temperature", per_filament("215")},
        {"enable_overhang_bridge_fan", per_filament("0")},
        {"fan_min_speed", per_filament("50")},
        {"fan_max_speed", per_filament("50")},
        {"close_fan_the_first_x_layers", per_filament("1")},
        {"full_fan_speed_layer", per_filament("0")},
        {"slow_down_for_layer_cooling", per_filament("0")},
        {"machine_start_gcode", PmStartGcode},
        {"machine_end_gcode", PmEndGcode},
    });
    return config;
}

// 10 x 10 x 2 mm cubes with their corner at the given XY, each printed with its 1-based filament.
void pm_add_cubes(Model &model, const std::vector<std::pair<Vec2d, int>> &cubes)
{
    for (const auto &[at, filament] : cubes) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(model.objects.size());
        ModelVolume *volume = object->add_volume(TriangleMesh(its_make_cube(10., 10., 2.)));
        volume->config.set("extruder", filament);
        object->add_instance()->set_offset(Vec3d(at.x(), at.y(), 0.));
        object->ensure_on_bed();
    }
}

std::string pm_slice(const DynamicPrintConfig &config, Model &model)
{
    Print print;
    print.apply(model, config);
    const StringObjectException err = print.validate();
    INFO("validate: " << err.string);
    REQUIRE(err.string.empty());
    if (resolve_print_mode(config).forced())
        CHECK(! print.has_wipe_tower());
    return Test::gcode(print);
}

// Two cubes on filaments 1 and 2, apart and left of every exclusion area.
std::string pm_slice_two_filaments(const DynamicPrintConfig &config)
{
    Model model;
    pm_add_cubes(model, { { Vec2d(40., 100.), 1 }, { Vec2d(80., 100.), 2 } });
    return pm_slice(config, model);
}

bool pm_is_live_t(const std::string &line)
{
    return line.size() >= 2 && line[0] == 'T' && std::isdigit((unsigned char) line[1]);
}

std::vector<std::string> pm_live_t_lines(const std::vector<std::string> &lines)
{
    std::vector<std::string> out;
    for (const std::string &l : lines)
        if (pm_is_live_t(l))
            out.push_back(l);
    return out;
}

size_t pm_index_of(const std::vector<std::string> &lines, const std::string &line, size_t from = 0)
{
    for (size_t i = from; i < lines.size(); ++ i)
        if (lines[i] == line)
            return i;
    return std::string::npos;
}

size_t pm_count_prefix(const std::vector<std::string> &lines, const std::string &prefix)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [&prefix](const std::string &l) { return l.rfind(prefix, 0) == 0; }));
}

// The part of the G-code a printer runs (no header with the time it was made, no config block).
std::string pm_executable(const std::string &gcode)
{
    const size_t begin = gcode.find("; EXECUTABLE_BLOCK_START");
    const size_t end   = gcode.find("; EXECUTABLE_BLOCK_END");
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    return gcode.substr(begin, end - begin);
}

} // namespace

TEST_CASE("Print modes: resolve_print_mode", "[PrintModes]")
{
    SECTION("support off is Multi whatever the mode") {
        const PrintModeState s = resolve_print_mode(pm_config(false, "copy", 3));
        CHECK(s.mode == pmMulti);
        CHECK(! s.forced());
    }
    SECTION("Single takes its tool") {
        const PrintModeState s = resolve_print_mode(pm_config(true, "single", 4));
        CHECK(s.mode == pmSingle);
        CHECK(s.tool == 4);
        CHECK(s.filament == 4);
    }
    SECTION("Single clamps the tool to the nozzles") {
        CHECK(resolve_print_mode(pm_config(true, "single", 12)).tool == 6);
    }
    SECTION("Copy and Mirror print filament 1 and heat slot 1 by default") {
        for (const char *mode : { "copy", "mirror" }) {
            const PrintModeState s = resolve_print_mode(pm_config(true, mode, 0));
            CHECK(s.copy_or_mirror());
            CHECK(s.filament == 0);
            CHECK(s.tool == 1);
        }
        CHECK(resolve_print_mode(pm_config(true, "copy", 5)).tool == 5);
    }
}

TEST_CASE("Print modes: the part fan repeat line", "[PrintModes]")
{
    CHECK(print_mode_fan_repeat_line("M106 S127", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=0.5\n");
    CHECK(print_mode_fan_repeat_line("M106 S255", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=1\n");
    CHECK(print_mode_fan_repeat_line("M106 S0", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=0\n");
    CHECK(print_mode_fan_repeat_line("M106 S89 ; enable fan", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=0.35\n");
    // P2 / P3 are the auxiliary and chamber fans, not the part fan.
    CHECK(print_mode_fan_repeat_line("M106 P2 S255", "fan1").empty());
    CHECK(print_mode_fan_repeat_line("M106 P3 S100", "fan1").empty());
    CHECK(print_mode_fan_repeat_line("M107", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=0\n");
    CHECK(print_mode_fan_repeat_line("M107 ; part fan off", "fan1") == "SET_FAN_SPEED FAN=fan1 SPEED=0\n");
    CHECK(print_mode_fan_repeat_line("M1070", "fan1").empty());
    CHECK(print_mode_fan_repeat_line("M106 S127", "").empty());
    CHECK(print_mode_fan_repeat_line("M107", "").empty());
}

TEST_CASE("Print modes: Copy and Mirror warn when the copying nozzle's part fan cannot follow", "[PrintModes]")
{
    const bool mirror = GENERATE(false, true);
    INFO((mirror ? "mirror" : "copy"));
    Model model;
    pm_add_cubes(model, { { Vec2d(40., 100.), 1 } });
    auto fan_warnings = [&model](const DynamicPrintConfig &config, bool valid = true) {
        Print print;
        print.apply(model, config);
        std::vector<StringObjectException> warnings;
        const StringObjectException err = print.validate(&warnings);
        INFO("validate: " << err.string);
        if (valid)
            CHECK(err.string.empty());
        else if (! err.string.empty())
            WARN("validate (not Klipper): " << err.string);
        size_t n = 0;
        for (const StringObjectException &w : warnings)
            if (w.opt_key == "tool_part_fan_name" && w.string.find("part fan of tool 1 will not run") != std::string::npos)
                ++ n;
        return n;
    };
    const char *mode = mirror ? "mirror" : "copy";
    // The M1D set-up: Klipper and a fan name for tool 1.
    CHECK(fan_warnings(pm_config(true, mode, 1)) == 0);
    {
        DynamicPrintConfig config = pm_config(true, mode, 1);
        config.option<ConfigOptionStrings>("tool_part_fan_name")->values = { "fan0", "", "", "", "", "", "" };
        CHECK(fan_warnings(config) == 1);
    }
    {
        DynamicPrintConfig config = pm_config(true, mode, 1);
        config.set_deserialize_strict({ { "gcode_flavor", "marlin2" } });
        // The warning comes before any error validate() may give for this test printer on Marlin.
        CHECK(fan_warnings(config, false) == 1);
    }
    // Single and Multi never repeat the fan.
    CHECK(fan_warnings(pm_config(true, "single", 1)) == 0);
}

TEST_CASE("Print modes: without print_mode_support Copy prints as Multi", "[PrintModes]")
{
    const std::string copy  = pm_slice_two_filaments(pm_config(false, "copy", 1, 7, false));
    const std::string multi = pm_slice_two_filaments(pm_config(false, "multi", 0, 7, false));
    CHECK(pm_executable(copy) == pm_executable(multi));
    const auto lines = pm_lines(multi);
    CHECK(pm_index_of(lines, "; PRINT_MODE: MULTI") != std::string::npos);
    CHECK(pm_index_of(lines, "COPY_PRINT") == std::string::npos);
    // Multi changes the tool between the two filaments.
    std::set<std::string> tools;
    for (const std::string &t : pm_live_t_lines(lines))
        tools.insert(t);
    CHECK(tools.size() == 2);
}

TEST_CASE("Print modes: Single prints everything with one tool", "[PrintModes]")
{
    const int  tool  = GENERATE(0, 3);
    const auto lines = pm_lines(pm_slice_two_filaments(pm_config(true, "single", tool)));
    INFO("tool " << tool);
    const std::string t = "T" + std::to_string(tool);

    // One live T line: the start G-code's.
    const auto tees = pm_live_t_lines(lines);
    REQUIRE(tees.size() == 1);
    CHECK(tees.front() == t);
    // The start sequence.
    const size_t sel = pm_index_of(lines, "; SELECTED_EXTRUDER: " + std::to_string(tool));
    REQUIRE(sel != std::string::npos);
    CHECK(lines[sel - 1] == "; PRINT_MODE: SINGLE");
    size_t i = sel + 1;
    if (tool != 0) {
        CHECK(lines[i++] == "M104 T0 S0");
        CHECK(lines[i++] == "M106 S0");
    } else
        CHECK(pm_index_of(lines, "M104 T0 S0") == std::string::npos);
    CHECK(lines[i++] == "M104 " + t + " S220");
    CHECK(lines[i++] == "M109 " + t + " S220");
    CHECK(lines[i++] == t);
    CHECK(lines[i++] == "M400");
    // After the start G-code, as SovolSlicer: the left tool ";T0"; a right slot ";T<n>" and a wait for its temperature.
    const size_t comment = pm_index_of(lines, ";" + t, i);
    REQUIRE(comment != std::string::npos);
    if (tool != 0) {
        const size_t wait = pm_index_of(lines, "M109 S220 " + t + " ; set nozzle temperature and wait for it to be reached", comment);
        REQUIRE(wait != std::string::npos);
        CHECK(wait - comment <= 3);
    }
    // The layer 2 temperature goes to the printing tool, and to no other.
    CHECK(pm_index_of(lines, "M104 S215 " + t + " ; set nozzle temperature") != std::string::npos);
    CHECK(pm_count_prefix(lines, "M104 S215") == 1);
    // No tower, no part fan handover.
    CHECK(pm_count_prefix(lines, "SET_FAN_SPEED") == 0);
    for (const std::string &l : lines)
        CHECK(l.find("WIPE_TOWER_START") == std::string::npos);
    // The footer.
    const size_t end = pm_index_of(lines, "END_PRINT");
    REQUIRE(end != std::string::npos);
    CHECK(pm_index_of(lines, "; Selected extruder: " + t, end) != std::string::npos);
    CHECK(pm_index_of(lines, "; print_mode = SINGLE_NOZZLE_PRINT", end) != std::string::npos);
}

TEST_CASE("Print modes: Single refuses a tool without a filament", "[PrintModes]")
{
    Model model;
    pm_add_cubes(model, { { Vec2d(40., 100.), 1 } });
    {
        Print print;
        print.apply(model, pm_config(true, "single", 3, 2));
        const StringObjectException err = print.validate();
        CHECK(err.string.find("Single mode prints with tool 3, but the project has no filament for that slot") != std::string::npos);
        CHECK(err.opt_key == "print_mode_tool");
    }
    {
        // Tool 1 has its filament (slot 2 of 2).
        Print print;
        print.apply(model, pm_config(true, "single", 1, 2));
        CHECK(print.validate().string.empty());
    }
}

TEST_CASE("Print modes: Copy and Mirror", "[PrintModes]")
{
    const bool        mirror = GENERATE(false, true);
    const std::string name   = mirror ? "MIRROR" : "COPY";
    INFO(name);
    const auto lines = pm_lines(pm_slice_two_filaments(pm_config(true, mirror ? "mirror" : "copy", 1)));

    // The start sequence, the macro, then no live T line.
    const size_t sel = pm_index_of(lines, "; SELECTED_EXTRUDER: 1");
    REQUIRE(sel != std::string::npos);
    CHECK(lines[sel - 1] == "; PRINT_MODE: " + name);
    const std::vector<std::string> start = { "T0", "M104 T0 S220", "M104 T1 S220", "M109 T1 S220", "M109 T0 S220", "T1", name + "_PRINT", "M400" };
    for (size_t i = 0; i < start.size(); ++ i)
        CHECK(lines[sel + 1 + i] == start[i]);
    const size_t macro = sel + start.size() - 1;
    for (size_t i = macro; i < lines.size(); ++ i)
        CHECK_FALSE(pm_is_live_t(lines[i]));
    CHECK(pm_index_of(lines, ";T0", macro) != std::string::npos);

    // Every M106 is followed by the right nozzle's fan at the same speed, the last one before END_PRINT too.
    size_t m106 = 0;
    for (size_t i = 0; i < lines.size(); ++ i) {
        if (lines[i].rfind("M106 S", 0) != 0)
            continue;
        ++ m106;
        REQUIRE(i + 1 < lines.size());
        INFO(lines[i]);
        REQUIRE(lines[i + 1].rfind("SET_FAN_SPEED FAN=fan1 SPEED=", 0) == 0);
        const int pwm = std::atoi(lines[i].c_str() + 6);
        const double speed = std::atof(lines[i + 1].c_str() + std::string("SET_FAN_SPEED FAN=fan1 SPEED=").size());
        CHECK(std::lround(speed * 100.) == std::lround(pwm * 100. / 255.));
    }
    CHECK(m106 >= 2);
    CHECK(pm_count_prefix(lines, "SET_FAN_SPEED") == m106);
    CHECK(pm_count_prefix(lines, "SET_FAN_SPEED FAN=fan0") == 0);
    const size_t end = pm_index_of(lines, "END_PRINT");
    REQUIRE(end != std::string::npos);
    size_t last_fan = end;
    while (last_fan > 0 && lines[last_fan].rfind("SET_FAN_SPEED", 0) != 0)
        -- last_fan;
    CHECK(lines[last_fan] == "SET_FAN_SPEED FAN=fan1 SPEED=0");

    // Both nozzles follow the temperature change after the first layer.
    const size_t t0 = pm_index_of(lines, "M104 S215 T0 ; set nozzle temperature");
    REQUIRE(t0 != std::string::npos);
    CHECK(lines[t0 + 1] == "M104 S215 T1 ; set nozzle temperature");

    CHECK(pm_index_of(lines, "; print_mode = " + name + "_PRINT", end) != std::string::npos);
    CHECK(pm_index_of(lines, "; Selected extruder: T1", end) != std::string::npos);
    // The exported config shows the area the mode keeps free.
    const std::string area = mirror ? "; bed_exclude_area = 138x0,360x0,360x300,138x300,138x0" :
                                      "; bed_exclude_area = 178x0,360x0,360x300,178x300,178x0";
    CHECK(pm_index_of(lines, area) != std::string::npos);
}

TEST_CASE("Print modes: Copy and Mirror keep objects out of the copy's half", "[PrintModes]")
{
    const bool mirror = GENERATE(false, true);
    INFO((mirror ? "mirror" : "copy"));
    const DynamicPrintConfig config = pm_config(true, mirror ? "mirror" : "copy", 1);
    {
        Model model;
        pm_add_cubes(model, { { Vec2d(100., 100.), 1 } }); // X 100-110: inside both
        Print print;
        print.apply(model, config);
        CHECK(print.validate().string.empty());
    }
    {
        Model model;
        pm_add_cubes(model, { { Vec2d(mirror ? 140. : 180., 100.), 1 } }); // past the mode's edge
        Print print;
        print.apply(model, config);
        CHECK(print.validate().string.find("exclusion area") != std::string::npos);
    }
    {
        // Multi on the same printer: the bed has no exclusion area.
        Model model;
        pm_add_cubes(model, { { Vec2d(180., 100.), 1 } });
        Print print;
        print.apply(model, pm_config(true, "multi", 0));
        CHECK(print.validate().string.empty());
    }
}

TEST_CASE("Print modes: a painted object prints with one filament", "[PrintModes]")
{
    const char *mode = GENERATE("single", "copy");
    INFO(mode);
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "painted";
    ModelVolume *volume = object->add_volume(TriangleMesh(its_make_cube(10., 10., 2.)));
    volume->config.set("extruder", 1);
    TriangleSelector selector(volume->mesh());
    // Half of the facets painted with filament 2.
    for (int f = 0; f < int(volume->mesh().its.indices.size()); f += 2)
        selector.set_facet(f, EnforcerBlockerType(2));
    REQUIRE(volume->mmu_segmentation_facets.set(selector));
    object->add_instance()->set_offset(Vec3d(40., 100., 0.));
    object->ensure_on_bed();

    {
        // Multi paints with both filaments.
        const auto lines = pm_lines(pm_slice(pm_config(true, "multi", 0, 7, false), model));
        std::set<std::string> tools;
        for (const std::string &t : pm_live_t_lines(lines))
            tools.insert(t);
        CHECK(tools.size() == 2);
    }
    const auto lines = pm_lines(pm_slice(pm_config(true, mode, 0), model));
    CHECK(pm_live_t_lines(lines).size() == (std::string(mode) == "single" ? 1 : 2)); // Copy: T0 and T1 of the start
    for (const std::string &l : lines)
        CHECK(l.find("WIPE_TOWER_START") == std::string::npos);
}

namespace {

// The Sovol system presets (with the Orca filament library their filaments inherit from), loaded once into a scratch
// data dir.
PresetBundle &pm_sovol_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("printmodes_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "Sovol", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

const char *PmM1dPrinter  = "Sovol M1D 0.4 nozzle";
const char *PmM1dProcess  = "0.20mm Standard @Sovol M1D 0.4 nozzle";
const char *PmM1dFilament = "M1D PLA";

} // namespace

// The sidebar's Print mode row (PR B) writes print_mode / print_mode_tool into PresetBundle::project_config, as the plate
// type: the 3MF keeps them and opening the project puts them back there, never into the process preset.
TEST_CASE("Print modes: the mode round-trips through a 3MF project", "[PrintModes][Preset]")
{
    PresetBundle &bundle = pm_sovol_bundle();
    // A fresh bundle's project config has the two keys, Multi by default.
    REQUIRE(bundle.project_config.option("print_mode") != nullptr);
    REQUIRE(bundle.project_config.option("print_mode_tool") != nullptr);
    CHECK(bundle.project_config.option("print_mode")->serialize() == "multi");

    REQUIRE(bundle.printers.select_preset_by_name(PmM1dPrinter, true));
    REQUIRE(bundle.prints.select_preset_by_name(PmM1dProcess, true));
    REQUIRE(bundle.filaments.select_preset_by_name(PmM1dFilament, true));
    bundle.filament_presets = { PmM1dFilament };
    // The process carries neither key, so the mode can never mark it modified.
    CHECK(bundle.prints.get_edited_preset().config.option("print_mode") == nullptr);
    CHECK(bundle.prints.get_edited_preset().config.option("print_mode_tool") == nullptr);

    // Copy on Right 3, as the sidebar writes it.
    bundle.project_config.set_key_value("print_mode", new ConfigOptionEnum<PrintModeType>(pmCopy));
    bundle.project_config.set_key_value("print_mode_tool", new ConfigOptionInt(3));
    DynamicPrintConfig cfg = bundle.full_config_secure();
    {
        const PrintModeState state = resolve_print_mode(cfg);
        CHECK(state.mode == pmCopy);
        CHECK(state.tool == 3);
        const ConfigOptionPoints *area = print_mode_exclude_area(state, cfg);
        REQUIRE(area != nullptr);
        CHECK(area->values.front().x() == Approx(178.));
    }

    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(Test::mesh(Test::TestMesh::cube_20x20x20));
    object->volumes.front()->name = object->name;
    object->add_instance()->set_offset(Vec3d(60., 100., 0.));
    object->ensure_on_bed();
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("printmodes_%%%%-%%%%.3mf");
    {
        PlateData *plate   = new PlateData();
        plate->plate_index = 0;
        plate->objects_and_instances.emplace_back(0, 0);
        StoreParams       sp;
        const std::string path_str = path.string();
        sp.path            = path_str.c_str();
        sp.model           = &model;
        sp.config          = &cfg;
        sp.plate_data_list = { plate };
        sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        REQUIRE(store_bbs_3mf(sp));
        release_PlateData_list(sp.plate_data_list);
    }

    // Another session: the slicer is in Multi when the project opens.
    bundle.project_config.set_key_value("print_mode", new ConfigOptionEnum<PrintModeType>(pmMulti));
    bundle.project_config.set_key_value("print_mode_tool", new ConfigOptionInt(0));

    DynamicPrintConfig        loaded;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    En3mfType                 type = En3mfType::From_BBS;
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    Semver                    version;
    Model reloaded = Model::read_from_archive(path.string(), &loaded, &substitutions, type,
                                              LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence, &plates,
                                              &project_presets, &version);
    release_PlateData_list(plates);
    REQUIRE(loaded.option("print_mode") != nullptr);
    CHECK(loaded.option("print_mode")->serialize() == "copy");
    REQUIRE(loaded.option("print_mode_tool") != nullptr);
    CHECK(loaded.option("print_mode_tool")->getInt() == 3);

    // Opening it (Plater::load_files -> load_config_model) puts the mode back into the project config.
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("printmodes_load_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    DynamicPrintConfig config;
    config.apply(FullPrintConfig::defaults());
    config += std::move(loaded);
    bundle.load_config_model(path.string(), std::move(config), version);
    set_data_dir(saved_data_dir);
    boost::filesystem::remove(path);

    CHECK(bundle.printers.get_edited_preset().config.opt_bool("print_mode_support"));
    CHECK(bundle.project_config.option("print_mode")->serialize() == "copy");
    CHECK(bundle.project_config.opt_int("print_mode_tool") == 3);
    CHECK(bundle.prints.get_edited_preset().config.option("print_mode") == nullptr);
    {
        const DynamicPrintConfig full  = bundle.full_config_secure();
        const PrintModeState     state = resolve_print_mode(full);
        CHECK(state.mode == pmCopy);
        CHECK(state.tool == 3);
        CHECK(state.filament == 0);
        CHECK(print_mode_exclude_area(state, full) != nullptr);
    }

    // The same project with another printer selected (no print_mode_support): the project keeps Copy, the print is Multi
    // and the plate has no mode area (the sidebar shows no Print mode row there).
    REQUIRE(bundle.printers.select_preset_by_name("Sovol SV06 0.4 nozzle", true));
    {
        const DynamicPrintConfig full = bundle.full_config_secure();
        CHECK_FALSE(full.opt_bool("print_mode_support"));
        CHECK(full.option("print_mode")->serialize() == "copy");
        const PrintModeState state = resolve_print_mode(full);
        CHECK(state.mode == pmMulti);
        CHECK_FALSE(state.forced());
        CHECK(print_mode_exclude_area(state, full) == nullptr);
    }
    REQUIRE(bundle.printers.select_preset_by_name(PmM1dPrinter, true));
    bundle.project_config.set_key_value("print_mode", new ConfigOptionEnum<PrintModeType>(pmMulti));
    bundle.project_config.set_key_value("print_mode_tool", new ConfigOptionInt(0));
}

namespace {

// A 20 x 20 x 2 mm table top on a 6 x 6 x 8 mm post, two parts of one object, its corner at the given XY. The top's
// support group prints its support interface with filament 2; everything else follows the object (filament 1).
void pm_add_table(Model &model, const Vec2d &at)
{
    ModelObject *object = model.add_object();
    object->name        = "table" + std::to_string(model.objects.size());
    TriangleMesh post(its_make_cube(6., 6., 8.));
    post.translate(7.f, 7.f, 0.f);
    TriangleMesh top(its_make_cube(20., 20., 2.));
    top.translate(0.f, 0.f, 8.f);
    object->add_volume(post)->config.set("extruder", 1);
    ModelVolume *top_volume = object->add_volume(top);
    top_volume->config.set("extruder", 1);
    top_volume->config.set_key_value("support_interface_filament", new ConfigOptionInt(2));
    object->add_instance()->set_offset(Vec3d(at.x(), at.y(), 0.));
    object->ensure_on_bed();
}

DynamicPrintConfig pm_support_config(const char *mode, int tool, bool by_object)
{
    DynamicPrintConfig config = pm_config(true, mode, tool, 7, false);
    config.set_deserialize_strict({
        {"enable_support", "1"},
        {"support_type", "normal(auto)"},
        {"support_filament", "0"},
        {"support_interface_filament", "0"},
        {"support_interface_top_layers", "2"},
        {"print_sequence", by_object ? "by object" : "by layer"},
    });
    return config;
}

// The 1-based filaments with a non-zero length on the "; filament used [mm] =" line.
std::vector<int> pm_used_filaments(const std::vector<std::string> &lines)
{
    std::vector<int> out;
    for (const std::string &l : lines) {
        const std::string key = "; filament used [mm] =";
        if (l.rfind(key, 0) != 0)
            continue;
        std::istringstream in(l.substr(key.size()));
        int                n = 0;
        for (std::string v; std::getline(in, v, ',');) {
            ++ n;
            if (std::atof(v.c_str()) > 0.)
                out.push_back(n);
        }
        break;
    }
    return out;
}

size_t pm_count_support_interface(const std::vector<std::string> &lines)
{
    return size_t(std::count_if(lines.begin(), lines.end(), [](const std::string &l) {
        return (l.rfind(";TYPE:", 0) == 0 || l.rfind("; FEATURE:", 0) == 0) && l.find("Support interface") != std::string::npos;
    }));
}

} // namespace

TEST_CASE("Print modes: a support group's own interface filament does not change the tool", "[PrintModes]")
{
    const bool by_object = GENERATE(false, true);
    INFO((by_object ? "by object" : "by layer"));
    Model model;
    pm_add_table(model, Vec2d(20., 100.));
    if (by_object)
        pm_add_table(model, Vec2d(100., 100.));

    {
        // Multi: the group's interface prints with filament 2, so the tool changes to T1.
        const auto lines = pm_lines(pm_slice(pm_support_config("multi", 0, by_object), model));
        std::set<std::string> tools;
        for (const std::string &t : pm_live_t_lines(lines))
            tools.insert(t);
        CHECK(tools.count("T1") == 1);
        CHECK(pm_count_support_interface(lines) > 0);
        CHECK(pm_used_filaments(lines) == std::vector<int>{ 1, 2 });
    }
    for (const auto &[mode, tool] : { std::pair<const char *, int>{ "copy", 1 }, std::pair<const char *, int>{ "single", 3 } }) {
        INFO(mode);
        Print print;
        print.apply(model, pm_support_config(mode, tool, by_object));
        REQUIRE(print.validate().string.empty());
        const auto lines = pm_lines(Test::gcode(print));
        const bool single = std::string(mode) == "single";
        // At the source: no support layer keeps an interface for another filament.
        const unsigned int filament = single ? 3u : 0u;
        for (const PrintObject *object : print.objects())
            for (const SupportLayer *layer : object->support_layers())
                for (const auto &kv : layer->interface_by_extruder)
                    if (! kv.second.entities.empty())
                        CHECK(kv.first == filament);
        // Only the start G-code's T lines.
        const std::vector<std::string> expected = single ? std::vector<std::string>{ "T3" } : std::vector<std::string>{ "T0", "T1" };
        CHECK(pm_live_t_lines(lines) == expected);
        // The support interface still prints, all with the mode's one filament.
        CHECK(pm_count_support_interface(lines) > 0);
        CHECK(pm_used_filaments(lines) == std::vector<int>{ int(filament) + 1 });
        // The first selection happens once, not once per object.
        const std::string t_comment = single ? ";T3" : ";T0";
        CHECK(size_t(std::count(lines.begin(), lines.end(), t_comment)) == 1);
        if (single)
            CHECK(pm_count_prefix(lines, "M109 S220 T3") == 1);
    }
}

TEST_CASE("Print modes: Copy and Mirror count no filament change", "[PrintModes]")
{
    const bool mirror = GENERATE(false, true);
    INFO((mirror ? "mirror" : "copy"));
    auto run = [mirror](double change_time, GCodeProcessorResult &result) {
        DynamicPrintConfig config = pm_config(true, mirror ? "mirror" : "copy", 1);
        config.set_deserialize_strict({
            {"machine_load_filament_time", change_time},
            {"machine_unload_filament_time", change_time},
            {"machine_tool_change_time", change_time},
        });
        Model model;
        pm_add_cubes(model, { { Vec2d(40., 100.), 1 }, { Vec2d(80., 100.), 2 } });
        Print print;
        print.apply(model, config);
        REQUIRE(print.validate().string.empty());
        return pm_lines(Test::gcode(print, result));
    };
    GCodeProcessorResult slow, quick;
    const auto lines = run(100., slow);
    run(0., quick);
    CHECK(slow.print_statistics.total_filamentchanges == 0);
    CHECK(std::none_of(slow.moves.begin(), slow.moves.end(), [](const GCodeProcessorResult::MoveVertex &m) { return m.type == EMoveType::Tool_change; }));
    const size_t normal = size_t(PrintEstimatedStatistics::ETimeMode::Normal);
    CHECK(std::abs(slow.print_statistics.modes[normal].time - quick.print_statistics.modes[normal].time) < 1.f);
    // Every path is booked to filament 1.
    CHECK(pm_used_filaments(lines) == std::vector<int>{ 1 });
    for (const GCodeProcessorResult::MoveVertex &m : slow.moves)
        if (m.type == EMoveType::Extrude)
            CHECK(m.extruder_id == 0);
    const size_t changes = pm_index_of(lines, "; total filament change = 0");
    if (pm_count_prefix(lines, "; total filament change") > 0)
        CHECK(changes != std::string::npos);
}
