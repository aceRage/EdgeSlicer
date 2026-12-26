#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/MultiNozzleUtils.hpp"
#include "libslic3r/NozzleOverride.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::Contains;
using Catch::Matchers::WithinAbs;

// H2D or H2C with another nozzle size (or process) left than right. An automatic filament map is decided before the walls are
// cut (test_filament_map_decision.cpp), rack pins and reach included, so those plates slice. Where the grouping still prints a
// filament with a nozzle its walls were not cut for (grouped_extruder_mismatch, NozzleProcess.hpp), or no map suits the pins
// (Print::rack_pin_conflict_error), the plate is refused.
// tests/recipes_h2d_grouping_faults.md, 6.

namespace {

PresetBundle &guard_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("sizeguard_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

struct Nozzles
{
    std::vector<double>      sizes;     // nozzle_diameter_override
    std::vector<std::string> processes; // nozzle_process_presets
    std::vector<std::string> changes;   // nozzle_process_edits
};

const Nozzles SAME{};
const Nozzles MIXED{ { 0.4, 0.6 }, {}, {} };
const Nozzles STRONG{ {}, { "0.20mm Standard @BBL H2D", "0.20mm Balanced Strength @BBL H2D" }, {} };

struct Printer
{
    std::string printer, process, filament;
};
const Printer H2D{ "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D" };
const Printer H2C{ "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C" };

struct Rack
{
    std::string         nozzles; // of the right extruder, "" = the printer's own
    std::vector<double> pins;    // filament_rack_nozzle_diameter, 0 = none
};

// The printer's settings with these nozzles. `mode` and `saved_map` are what the project holds when the per-nozzle values are
// filled in.
DynamicPrintConfig filled_config(const Printer &printer, const Nozzles &nozzles, size_t filaments, const std::vector<int> &saved_map,
                                 const std::string &mode = "Auto For Flush", const Rack &rack = {})
{
    PresetBundle &b = guard_bundle();
    REQUIRE(b.printers.select_preset_by_name(printer.printer, true));
    REQUIRE(b.prints.select_preset_by_name(printer.process, true));
    REQUIRE(b.filaments.select_preset_by_name(printer.filament, true));
    b.filament_presets = { printer.filament };
    const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, printer.filament);
    const DynamicPrintConfig kept = b.project_config;
    b.project_config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats(nozzles.sizes.empty() ? std::vector<double>{ 0. } : nozzles.sizes));
    b.project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings(nozzles.processes));
    b.project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(nozzles.changes));
    b.project_config.set_key_value("filament_map", new ConfigOptionInts(saved_map));
    b.project_config.set_deserialize_strict("filament_map_mode", mode);
    if (!rack.nozzles.empty())
        b.project_config.set_key_value("extruder_rack_nozzle_override", new ConfigOptionStrings({ "", rack.nozzles }));
    if (!rack.pins.empty())
        b.project_config.set_key_value("filament_rack_nozzle_diameter", new ConfigOptionFloats(rack.pins));
    DynamicPrintConfig cfg = b.full_config_secure();
    b.project_config       = kept;
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. }, { "wipe_tower_y", 250. }, { "brim_type", "no_brim" }, { "skirt_loops", 0 } });
    return cfg;
}

// The H2D 0.4 with these nozzles and an automatic map, or the manual one given.
DynamicPrintConfig h2d_config(const Nozzles &nozzles, size_t filaments, const std::string &manual_map, bool by_object = false,
                              const std::vector<int> &saved_map = { 1 })
{
    DynamicPrintConfig cfg = filled_config(H2D, nozzles, filaments, saved_map);
    cfg.set_deserialize_strict("print_sequence", by_object ? "by object" : "by layer");
    // The plate's own map comes after the per-nozzle values were filled in, as in the GUI and the CLI.
    if (!manual_map.empty())
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", manual_map } });
    return cfg;
}

// Three filaments of which 1 and 3 change cheaply, so that a grouping that may save flushing puts them on one nozzle.
DynamicPrintConfig moving_config(const Printer &printer, const Nozzles &nozzles, const std::string &mode, const std::vector<int> &map,
                                 const Rack &rack = {})
{
    DynamicPrintConfig cfg = filled_config(printer, nozzles, 3, map, mode, rack);
    cfg.set_deserialize_strict({ { "wipe_tower_y", 220. }, { "flush_multiplier", "1" }, { "flush_volumes_matrix", "0,700,100,700,0,700,100,700,0" },
                                 { "filament_map_mode", mode } });
    cfg.set_key_value("filament_map", new ConfigOptionInts(map));
    return cfg;
}

// Filament 3 pinned to a rack nozzle, print by layer or by object.
DynamicPrintConfig pinned_config(const Nozzles &nozzles, const Rack &rack, bool by_object, const std::vector<int> &saved_map = { 1, 2, 1 },
                                 const std::string &mode = "Auto For Flush")
{
    DynamicPrintConfig cfg = moving_config(H2C, nozzles, mode, saved_map, rack);
    cfg.set_deserialize_strict("print_sequence", by_object ? "by object" : "by layer");
    return cfg;
}

void add_box(Model &model, double x, int filament)
{
    TriangleMesh mesh = make_cube(16., 16., 2.);
    mesh.translate(float(x), 150.f, 0.f);
    ModelObject *object = model.add_object();
    object->name        = "box" + std::to_string(model.objects.size());
    object->add_volume(mesh);
    object->volumes.front()->name = object->name;
    object->config.set("extruder", filament);
    object->add_instance();
}

// Boxes in the strips only one nozzle reaches: the left one prints `left`, the right one `right`.
void add_strip_boxes(Model &model, int left, int right)
{
    add_box(model, 4., left);
    add_box(model, 330., right);
}

// One box per filament where both nozzles reach.
void add_middle_boxes(Model &model)
{
    for (int filament = 1; filament <= 3; ++filament)
        add_box(model, 60. + 60. * filament, filament);
}

struct Outcome
{
    std::string          error;
    std::map<int, float> wall_width; // of each filament's outer walls above the first layer
    std::vector<int>     map;        // filament -> extruder, 1-based
};

Outcome slice(Print &print, const Model &model, const DynamicPrintConfig &cfg)
{
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.set_status_silent();
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("size_%%%%-%%%%.gcode");
    Outcome                       out;
    out.error = print.validate().string;
    if (!out.error.empty())
        return out;
    GCodeProcessorResult          result;
    try {
        print.process();
        print.export_gcode(path.string(), &result, nullptr);
    } catch (const SlicingError &ex) {
        out.error = ex.what();
    }
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
    for (const GCodeProcessorResult::MoveVertex &m : result.moves)
        if (m.type == EMoveType::Extrude && m.extrusion_role == erExternalPerimeter && m.position.z() > 0.5f)
            out.wall_width[int(m.extruder_id) + 1] = std::max(out.wall_width[int(m.extruder_id) + 1], m.width);
    out.map = print.config().filament_map.values;
    return out;
}

// The outer walls of filament 1, 2, ... are this wide.
void check_widths(const Outcome &out, const std::vector<double> &widths)
{
    REQUIRE(out.wall_width.size() == widths.size());
    for (size_t f = 0; f < widths.size(); ++f) {
        CAPTURE(f + 1, out.map);
        CHECK_THAT(out.wall_width.at(int(f) + 1), WithinAbs(widths[f], 0.02));
    }
}

// Filament -> the value of `key` its box was cut with.
std::map<int, int> region_ints(const Print &print, const std::string &key)
{
    std::map<int, int> out;
    for (const PrintObject *object : print.objects())
        out[object->model_object()->config.extruder()] = object->printing_region(0).config().option(key)->getInt();
    return out;
}

} // namespace

// ---- Plates that used to be refused: the map is decided before the cut now ----------------------------------------

TEST_CASE("H2D with mixed nozzle sizes: an automatic map that swaps the nozzles slices, cut for the nozzles that print", "[NozzleSizeGuard][GCode]")
{
    const bool by_object = GENERATE(false, true);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        Model model;
        add_strip_boxes(model, 2, 1);
        DynamicPrintConfig cfg = h2d_config(MIXED, 2, "", by_object);
        const auto         check = [](const Outcome &out) {
            CHECK(out.error == "");
            CHECK(out.map == std::vector<int>{ 2, 1 });
            check_widths(out, { 0.62, 0.42 });
        };
        Print print;
        for (int pass = 0; pass < 2; ++pass) // slicing again changes nothing
            check(slice(print, model, cfg));
        // The same map set by hand, in the same session.
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "2,1" } });
        check(slice(print, model, cfg));
    }
}

TEST_CASE("H2D with mixed nozzle sizes: three filaments on an automatic map", "[NozzleSizeGuard][GCode]")
{
    Model model;
    add_strip_boxes(model, 2, 1);
    add_box(model, 160., 3);
    Print         print;
    const Outcome automatic = slice(print, model, h2d_config(MIXED, 3, ""));
    CHECK(automatic.error == "");
    REQUIRE(automatic.map.size() == 3);
    CHECK(automatic.map[0] == 2);
    CHECK(automatic.map[1] == 1);
    check_widths(automatic, { 0.62, 0.42, automatic.map[2] == 2 ? 0.62 : 0.42 }); // either nozzle reaches box 3
    const Outcome manual = slice(print, model, h2d_config(MIXED, 3, "2,1,2"));
    CHECK(manual.error == "");
    check_widths(manual, { 0.62, 0.42, 0.62 });
}

TEST_CASE("H2D with mixed nozzle sizes: an automatic map that matches the cut slices", "[NozzleSizeGuard][GCode]")
{
    Model model;
    add_strip_boxes(model, 1, 2);
    Print print;
    for (int pass = 0; pass < 2; ++pass) {
        const Outcome out = slice(print, model, h2d_config(MIXED, 2, ""));
        CHECK(out.error == "");
        CHECK(out.map == std::vector<int>{ 1, 2 });
        check_widths(out, { 0.42, 0.62 });
    }
}

TEST_CASE("H2D with one nozzle size is never refused", "[NozzleSizeGuard][GCode]")
{
    const size_t filaments = GENERATE(2, 3);
    const bool   by_object = GENERATE(false, true);
    DYNAMIC_SECTION(filaments << " filaments, " << (by_object ? "by object" : "by layer"))
    {
        Model model;
        add_strip_boxes(model, 2, 1);
        if (filaments == 3)
            add_box(model, 160., 3);
        DynamicPrintConfig cfg = h2d_config(SAME, filaments, "", by_object);
        if (by_object) // such a plate prints with its saved map
            cfg.set_deserialize_strict("filament_map", filaments == 2 ? "2,1" : "2,1,2");
        Print         print;
        const Outcome out = slice(print, model, cfg);
        CHECK(out.error == "");
        CHECK(out.map[0] == 2);
        CHECK(out.map[1] == 1);
    }
}

TEST_CASE("H2D with a process of its own on one nozzle", "[NozzleSizeGuard][GCode]")
{
    Model model;
    add_strip_boxes(model, 2, 1);
    Print print;
    // The right nozzle's process has 6 top layers, the left one's 5.
    const auto check_processes = [&print](const Outcome &out) {
        CHECK(out.error == "");
        CHECK(out.map[0] == 2);
        CHECK(out.map[1] == 1);
        std::map<int, int> expected;
        for (size_t f = 0; f < out.map.size(); ++f)
            expected[int(f) + 1] = out.map[f] == 2 ? 6 : 5;
        CHECK(region_ints(print, "top_shell_layers") == expected);
    };
    SECTION("other infill or walls: each part takes the process of the nozzle that prints it")
    {
        check_processes(slice(print, model, h2d_config(STRONG, 2, "")));
        check_processes(slice(print, model, h2d_config(STRONG, 2, "2,1")));
    }
    SECTION("three filaments, one of them on the right nozzle in the slice before")
    {
        const auto region_values = [](const ConfigBase &config) {
            return dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_region_values"))->vserialize();
        };
        add_box(model, 160., 3);
        const DynamicPrintConfig       cfg = h2d_config(STRONG, 3, "", false, { 1, 2, 1 });
        const std::vector<std::string> cut = region_values(cfg);
        REQUIRE(cut.size() == 3);
        REQUIRE(cut[0] != cut[1]);
        check_processes(slice(print, model, cfg));
        check_processes(slice(print, model, h2d_config(STRONG, 3, "2,1,2", false, { 1, 2, 1 })));
        CHECK(region_values(print.full_print_config()) == std::vector<std::string>{ cut[1], cut[0], cut[1] });
    }
    SECTION("three filaments, all on the left nozzle in the slice before")
    {
        add_box(model, 160., 3);
        check_processes(slice(print, model, h2d_config(STRONG, 3, "", false, { 1, 1, 1 })));
        check_processes(slice(print, model, h2d_config(STRONG, 3, "2,1,2", false, { 1, 1, 1 })));
    }
    SECTION("other speeds only: they follow the grouping, so nothing is wrong")
    {
        const Nozzles slow{ {}, {}, { "T2\nouter_wall_speed = 60" } };
        DynamicPrintConfig cfg = h2d_config(slow, 2, "");
        REQUIRE_FALSE(cfg.option<ConfigOptionStrings>("nozzle_filament_tool")->values.empty()); // the right nozzle has its own
        CHECK(slice(print, model, cfg).error == "");
    }
    SECTION("the plate's process by name")
    {
        const Nozzles named{ {}, { "", "0.20mm Standard @BBL H2D" }, {} };
        CHECK(slice(print, model, h2d_config(named, 2, "")).error == "");
    }
}

// ---- Plates that are still refused ---------------------------------------------------------------------------------

// Nozzle Manual cuts the walls for the set map, and without rack pins the grouping still moves filaments to save flushing.
TEST_CASE("Nozzle Manual without rack pins: refused when the grouping moves a filament to a nozzle that cuts differently", "[NozzleSizeGuard][GCode]")
{
    Model model;
    add_middle_boxes(model);
    Print              print;
    const std::string  sizes   = "was sliced for the left nozzle (0.4 mm), but the filament grouping prints it with the right nozzle (0.6 mm). "
                                 "Set the filament map to manual";
    const std::string  process = "was sliced with the process of the left nozzle, but the filament grouping prints it with the right nozzle, "
                                 "which has another process. Set the filament map to manual";
    SECTION("H2D, two nozzle sizes")
    {
        const Outcome out = slice(print, model, moving_config(H2D, MIXED, "Nozzle Manual", { 1, 1, 1 }));
        CHECK_THAT(out.error, Contains(sizes));
        CHECK_THAT(out.error, Contains("Filament 1 "));
        // What the message asks for, in the same session.
        const Outcome manual = slice(print, model, moving_config(H2D, MIXED, "Manual", { 2, 1, 2 }));
        CHECK(manual.error == "");
        CHECK(manual.map == std::vector<int>{ 2, 1, 2 });
        check_widths(manual, { 0.62, 0.42, 0.62 });
    }
    SECTION("H2C, two nozzle sizes")
    {
        CHECK_THAT(slice(print, model, moving_config(H2C, MIXED, "Nozzle Manual", { 1, 1, 1 })).error, Contains(sizes));
        const Outcome manual = slice(print, model, moving_config(H2C, MIXED, "Manual", { 2, 2, 1 }));
        CHECK(manual.error == "");
        check_widths(manual, { 0.62, 0.62, 0.42 });
    }
    SECTION("H2D, a process of its own on one nozzle")
    {
        CHECK_THAT(slice(print, model, moving_config(H2D, STRONG, "Nozzle Manual", { 1, 1, 1 })).error, Contains(process));
        CHECK(slice(print, model, moving_config(H2D, STRONG, "Manual", { 2, 1, 2 })).error == "");
        CHECK(region_ints(print, "top_shell_layers") == std::map<int, int>{ { 1, 6 }, { 2, 5 }, { 3, 6 } });
    }
    SECTION("nozzles that cut alike: not refused")
    {
        CHECK(slice(print, model, moving_config(H2D, SAME, "Nozzle Manual", { 1, 1, 1 })).error == "");
    }
    SECTION("by object the set map prints, so nothing is refused")
    {
        DynamicPrintConfig cfg = moving_config(H2D, MIXED, "Nozzle Manual", { 1, 2, 1 });
        cfg.set_deserialize_strict("print_sequence", "by object");
        const Outcome out = slice(print, model, cfg);
        CHECK(out.error == "");
        CHECK(out.map == std::vector<int>{ 1, 2, 1 });
        check_widths(out, { 0.42, 0.62, 0.42 });
    }
}

// 312: only the right nozzle reaches the box. 4: only the left one. 160: both.
const Rack PINNED_06{ "0.4,0.4,0.6", { 0., 0., 0.6 } };

// A 0.6 mm rack pin leaves no room for another filament's 0.4 mm nozzle on the right, and the left nozzle does not reach that
// one's part. By layer such a plate slices with a warning about the two sizes.
TEST_CASE("H2C: by object a plate no map suits is refused with the part to move and the pin", "[NozzleSizeGuard][RackDecision][GCode]")
{
    const bool other_size = GENERATE(true, false);
    const bool by_object  = GENERATE(true, false);
    DYNAMIC_SECTION((other_size ? "another nozzle size" : "another process") << (by_object ? ", by object" : ", by layer"))
    {
        const Nozzles nozzles = other_size ? Nozzles{ { 0.2, 0.4 }, {}, {} } : Nozzles{ {}, {}, { "T2\nwall_loops = 4" } };
        const auto    plate   = [](double first_x) {
            Model model;
            add_box(model, 4., 2);
            add_box(model, first_x, 1);
            add_box(model, 160., 3);
            return model;
        };
        const Model held = plate(312.);
        Print       print;
        if (by_object)
            for (int pass = 0; pass < 2; ++pass) {
                const Outcome out = slice(print, held, pinned_config(nozzles, PINNED_06, true));
                CHECK(print.filament_map_decided());
                CHECK_THAT(out.error, Contains("Filament 1 has to print with the right nozzle (0.4 mm), because the left nozzle does not reach box2. "
                                               "Filament 3 is pinned to a 0.6 mm rack nozzle"));
                CHECK_THAT(out.error, Contains("Move it to where the left nozzle reaches, or remove the rack nozzle size of filament 3."));
            }
        else {
            const Outcome out = slice(print, held, pinned_config(nozzles, PINNED_06, false));
            CHECK(out.error == "");
            CHECK(out.map == std::vector<int>{ 2, 1, 2 });
            check_widths(out, { 0.42, other_size ? 0.22 : 0.42, 0.62 });
        }
        // Both ways out, in the same session.
        const Outcome unpinned = slice(print, held, pinned_config(nozzles, { "0.4,0.4,0.6", {} }, by_object));
        CHECK(unpinned.error == "");
        REQUIRE(unpinned.map.size() == 3);
        CHECK(unpinned.map[0] == 2);
        CHECK(unpinned.map[1] == 1);
        const double  left_width = other_size ? 0.22 : 0.42;
        check_widths(unpinned, { 0.42, left_width, unpinned.map[2] == 2 ? 0.42 : left_width });
        const Outcome moved = slice(print, plate(230.), pinned_config(nozzles, PINNED_06, by_object));
        CHECK(moved.error == "");
        CHECK(moved.map == std::vector<int>{ 1, 1, 2 });
        check_widths(moved, { left_width, left_width, 0.62 });
        if (!other_size)
            CHECK(region_ints(print, "wall_loops") == std::map<int, int>{ { 1, 2 }, { 2, 2 }, { 3, 2 } });
        // By hand the plate slices, but the job changes between two rack nozzle sizes.
        const Outcome manual = slice(print, held, pinned_config(nozzles, PINNED_06, by_object, { 2, 1, 2 }, "Manual"));
        CHECK(manual.error == "");
        CHECK(manual.map == std::vector<int>{ 2, 1, 2 });
        check_widths(manual, { 0.42, left_width, 0.62 });
    }
}

TEST_CASE("H2C with nozzles that cut alike: a part only the right nozzle reaches beside a 0.6 rack pin", "[NozzleSizeGuard][RackDecision][GCode]")
{
    Model model;
    add_box(model, 4., 2);
    add_box(model, 312., 1);
    add_box(model, 160., 3);
    Print print;
    // By object the pin used to move filament 1 to the left nozzle, 3 mm outside its reach.
    CHECK_THAT(slice(print, model, pinned_config(SAME, PINNED_06, true, { 2, 1, 2 })).error, Contains("because the left nozzle does not reach box2"));
    CHECK_FALSE(print.filament_map_decided());
    // By layer such a plate slices with a warning about the two sizes.
    CHECK(slice(print, model, pinned_config(SAME, PINNED_06, false, { 2, 1, 2 })).error == "");
}

TEST_CASE("H2C: a brim does not keep a filament on the rack beside a pin to another size", "[NozzleSizeGuard][RackDecision][GCode]")
{
    Model model;
    add_box(model, 4., 2);
    add_box(model, 304., 1); // the left nozzle reaches the box to X 325, but not its brim
    add_box(model, 160., 3);
    DynamicPrintConfig cfg = pinned_config({ { 0.2, 0.4 }, {}, {} }, PINNED_06, false);
    cfg.set_deserialize_strict({ { "brim_type", "outer_only" }, { "brim_width", 8. } });
    Print         print;
    const Outcome out = slice(print, model, cfg);
    CHECK(out.error == "");
    CHECK(out.map == std::vector<int>{ 1, 1, 2 });
}

TEST_CASE("H2C: a filament pinned to a nozzle size both sides have is cut for the nozzle that prints it", "[NozzleSizeGuard][RackDecision][GCode]")
{
    const std::string      rack  = GENERATE(std::string("0.4,0.4,0.4"), std::string("0.4,0.4,0.6"));
    const std::vector<int> saved = GENERATE(std::vector<int>{ 1, 2, 1 }, std::vector<int>{ 1, 1, 1 });
    DYNAMIC_SECTION("rack " << rack << ", saved map " << saved[0] << saved[1] << saved[2])
    {
        const Nozzles four_walls{ {}, {}, { "T2\nwall_loops = 4" } };
        Model         model;
        add_box(model, 4., 2);
        add_box(model, 312., 1);
        add_box(model, 160., 3);
        const Rack pinned{ rack, { 0., 0., 0.4 } };
        Print      print;
        for (const bool by_object : { false, true }) {
            CAPTURE(by_object);
            const Outcome out = slice(print, model, pinned_config(four_walls, pinned, by_object, saved));
            CHECK(print.filament_map_decided());
            CHECK(out.error == "");
            CHECK(out.map == std::vector<int>{ 2, 1, 2 });
            CHECK(region_ints(print, "wall_loops") == std::map<int, int>{ { 1, 4 }, { 2, 2 }, { 3, 4 } });
        }
        CHECK(slice(print, model, moving_config(H2C, four_walls, "Manual", { 2, 1, 2 }, pinned)).error == "");
        CHECK(region_ints(print, "wall_loops") == std::map<int, int>{ { 1, 4 }, { 2, 2 }, { 3, 4 } });
    }
}

// Filaments 1 and 3 change cheaply, so the grouping would put them both on the right.
TEST_CASE("H2C: a filament pinned to the left nozzle's size stays off a rack that prints another size", "[NozzleSizeGuard][RackDecision][GCode]")
{
    const bool by_object = GENERATE(false, true);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        Model model;
        add_box(model, 4., 2);
        add_box(model, 312., 1);
        add_box(model, 160., 3);
        Print         print;
        const Outcome out = slice(print, model, pinned_config({ { 0.6, 0.4 }, {}, {} }, PINNED_06, by_object));
        CHECK(out.error == "");
        CHECK(out.map == std::vector<int>{ 2, 1, 1 });
        check_widths(out, { 0.42, 0.62, 0.62 });
    }
}

// The saved map had no filament on the right, so nothing showed what its process asks.
TEST_CASE("H2C with several nozzle sizes in the rack: a filament moved to the right nozzle takes that nozzle's process", "[NozzleSizeGuard][RackDecision][GCode]")
{
    const std::vector<int> saved     = GENERATE(std::vector<int>{ 1, 1, 1 }, std::vector<int>{ 1, 2, 1 }, std::vector<int>{ 2, 2, 2 });
    const bool             by_object = GENERATE(false, true);
    DYNAMIC_SECTION("saved map " << saved[0] << saved[1] << saved[2] << (by_object ? ", by object" : ", by layer"))
    {
        Model model;
        add_box(model, 4., 2);
        add_box(model, 312., 1);
        add_box(model, 160., 3);
        const Rack unpinned{ "0.4,0.4,0.6", {} };
        Print      print;
        const auto check = [&](const Nozzles &nozzles, int left_loops, bool manual) {
            CAPTURE(manual);
            DynamicPrintConfig cfg = pinned_config(nozzles, unpinned, by_object, saved);
            if (manual) // the plate's own map comes after the fill
                cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "2,1,2" } });
            const Outcome out = slice(print, model, cfg);
            CHECK(out.error == "");
            REQUIRE(out.map.size() == 3);
            CHECK(out.map[0] == 2);
            CHECK(out.map[1] == 1);
            std::map<int, int> loops;
            for (int f = 1; f <= 3; ++f)
                loops[f] = out.map[size_t(f) - 1] == 2 ? 3 : left_loops;
            CHECK(region_ints(print, "wall_loops") == loops);
            return out;
        };
        for (const bool manual : { false, true }) {
            check({ {}, {}, { "T2\nwall_loops = 3" } }, 2, manual);
            // The 0.2 mm nozzle's own standard process has 4.
            const Outcome out = check({ { 0.2, 0.4 }, {}, { "T2\nwall_loops = 3" } }, 4, manual);
            check_widths(out, { 0.42, 0.22, out.map[2] == 2 ? 0.42 : 0.22 });
        }
    }
}

// Nozzle Manual groups again after the cut and can use a rack nozzle of the left nozzle's size, which has its own process.
TEST_CASE("H2C Nozzle Manual: a rack nozzle of another size with another process than the walls' is refused", "[NozzleSizeGuard][RackDecision][GCode]")
{
    Model model;
    add_box(model, 100., 1);
    add_box(model, 160., 2);
    add_box(model, 220., 3);
    Print      print;
    const auto run = [&](const Nozzles &nozzles, const std::string &rack) {
        return slice(print, model, moving_config(H2C, nozzles, "Nozzle Manual", { 1, 1, 1 }, { rack, {} }));
    };
    const auto refused = Contains("was sliced with the process of the left nozzle, but the filament grouping prints it with the right nozzle");
    CHECK_THAT(run({ { 0.6, 0.4 }, {}, { "T1\nwall_loops = 3" } }, "0.4,0.4,0.6").error, refused);
    CHECK_THAT(run({ { 0.4, 0.6 }, {}, { "T1\nwall_loops = 3" } }, "0.6,0.6,0.4").error, refused);
    // Only the rack size has a process of its own.
    CHECK_THAT(run({ { 0.6, 0.4 }, {}, { "T2:0.6\nwall_loops = 5" } }, "0.4,0.4,0.6").error, refused);
    // The same process for both: the walls suit the rack nozzle.
    const std::vector<std::pair<Nozzles, std::string>> alike{ { { { 0.6, 0.4 }, {}, {} }, "0.4,0.4,0.6" },
                                                              { { { 0.6, 0.4 }, {}, { "T2\nwall_loops = 4" } }, "0.4,0.4,0.6" },
                                                              { { { 0.2, 0.4 }, {}, {} }, "0.4,0.4,0.6,0.2" } };
    for (const auto &[nozzles, rack] : alike) {
        const Outcome out = run(nozzles, rack);
        CHECK(out.error == "");
        CHECK(out.map == std::vector<int>{ 2, 2, 1 });
        check_widths(out, std::vector<double>(3, nozzles.sizes.front() + 0.02));
    }
}

// When the early decision fails (Print::apply() goes on with the map it was given), the plate is cut for that map and the
// slice's own grouping decides another. No plate is known on which only the early one fails, so the check is asked directly.
TEST_CASE("A grouping other than the map the plate was cut for is reported, on each layer", "[NozzleSizeGuard]")
{
    const Nozzles            nozzles = GENERATE(MIXED, STRONG, SAME);
    DynamicPrintConfig       full    = h2d_config(nozzles, 2, "");
    apply_nozzle_diameter_override(full); // as Print::apply() does
    PrintConfig              config;
    config.apply(full, true);
    const int cut[] = { int(nozzle_for_filament(config, 1)), int(nozzle_for_filament(config, 2)) };

    std::vector<MultiNozzleUtils::NozzleInfo> list(2);
    for (int e = 0; e < 2; ++e) {
        list[e].diameter    = config.nozzle_diameter.values[e] == 0.6 ? "0.6" : "0.4";
        list[e].volume_type = nvtStandard;
        list[e].extruder_id = e;
        list[e].group_id    = e;
    }
    const std::vector<unsigned int> used{ 0, 1 };
    const auto mismatch = [&](const std::vector<std::vector<int>> &layers) {
        const auto group = MultiNozzleUtils::LayeredNozzleGroupResult::create(layers, list, used,
                                                                              std::vector<std::vector<unsigned int>>(layers.size(), used));
        REQUIRE(group);
        return grouped_extruder_mismatch(config, full, *group);
    };
    const std::vector<int> as_cut{ cut[0], cut[1] }, moved{ 1 - cut[0], cut[1] };
    CHECK(mismatch({ as_cut, as_cut }) == "");
    const bool alike = nozzles.sizes.empty() && nozzles.processes.empty();
    for (const std::vector<std::vector<int>> &layers : { std::vector<std::vector<int>>{ moved, moved }, { as_cut, moved } }) {
        const std::string error = mismatch(layers);
        if (alike)
            CHECK(error == "");
        else {
            CHECK_THAT(error, Contains("Filament 1 was sliced "));
            CHECK_THAT(error, Contains(nozzles.sizes.empty() ? "which has another process" : " mm), but the filament grouping prints it with the "));
        }
    }
}
