#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/Model.hpp"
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

// H2D with another nozzle size (or process) left than right: an automatic filament map is decided after the walls are cut,
// so the grouping can print a filament with a nozzle its walls were not cut for. Such a plate is refused until the map is
// decided first (grouped_extruder_mismatch, NozzleProcess.hpp). tests/recipes_h2d_grouping_faults.md, 6.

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

// The H2D 0.4 with these nozzles and an automatic map, or the manual one given. `saved_map` is what the project holds when
// the per-nozzle values are filled in.
DynamicPrintConfig h2d_config(const Nozzles &nozzles, size_t filaments, const std::string &manual_map, bool by_object = false,
                              const std::vector<int> &saved_map = { 1 })
{
    const std::string filament = "Bambu PLA Basic @BBL H2D";
    PresetBundle     &b        = guard_bundle();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.filament_presets = { filament };
    const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, filament);
    b.project_config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats(nozzles.sizes.empty() ? std::vector<double>{ 0. } : nozzles.sizes));
    b.project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings(nozzles.processes));
    b.project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(nozzles.changes));
    b.project_config.set_key_value("filament_map", new ConfigOptionInts(saved_map));
    DynamicPrintConfig cfg = b.full_config_secure();
    b.project_config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats{ 0. });
    b.project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings());
    b.project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings());
    b.project_config.set_key_value("filament_map", new ConfigOptionInts{ 1 });
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. }, { "wipe_tower_y", 250. }, { "brim_type", "no_brim" }, { "skirt_loops", 0 },
                                 { "print_sequence", by_object ? "by object" : "by layer" } });
    // The plate's own map comes after the per-nozzle values were filled in, as in the GUI and the CLI.
    if (!manual_map.empty())
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", manual_map } });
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
    REQUIRE(print.validate().string.empty());
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("size_%%%%-%%%%.gcode");
    Outcome                       out;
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

} // namespace

TEST_CASE("H2D with mixed nozzle sizes: an automatic map that swaps the nozzles is refused", "[NozzleSizeGuard][GCode]")
{
    const bool by_object = GENERATE(false, true);
    DYNAMIC_SECTION((by_object ? "by object" : "by layer"))
    {
        Model model;
        add_strip_boxes(model, 2, 1);
        DynamicPrintConfig cfg = h2d_config(MIXED, 2, "", by_object);
        if (by_object) // such a plate prints with its saved map
            cfg.set_deserialize_strict("filament_map", "2,1");
        Print print;
        for (int pass = 0; pass < 2; ++pass) { // slicing again changes nothing
            const Outcome out = slice(print, model, cfg);
            CHECK_THAT(out.error, Contains("was sliced for the left nozzle (0.4 mm), but the automatic filament grouping prints it with the right "
                                           "nozzle (0.6 mm). Set the filament map to manual"));
            CHECK_THAT(out.error, Contains("Filament 1 "));
        }
        // What the message asks for, in the same session.
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "2,1" } });
        const Outcome manual = slice(print, model, cfg);
        CHECK(manual.error == "");
        CHECK(manual.map == std::vector<int>{ 2, 1 });
        CHECK_THAT(manual.wall_width.at(1), WithinAbs(0.62, 0.02));
        CHECK_THAT(manual.wall_width.at(2), WithinAbs(0.42, 0.02));
    }
}

TEST_CASE("H2D with mixed nozzle sizes: three filaments on an automatic map", "[NozzleSizeGuard][GCode]")
{
    Model model;
    add_strip_boxes(model, 2, 1);
    add_box(model, 160., 3);
    Print         print;
    const Outcome automatic = slice(print, model, h2d_config(MIXED, 3, ""));
    CHECK_THAT(automatic.error, Contains("Filament 1 was sliced for the left nozzle (0.4 mm)"));
    const Outcome manual = slice(print, model, h2d_config(MIXED, 3, "2,1,2"));
    CHECK(manual.error == "");
    CHECK_THAT(manual.wall_width.at(1), WithinAbs(0.62, 0.02));
    CHECK_THAT(manual.wall_width.at(2), WithinAbs(0.42, 0.02));
    CHECK_THAT(manual.wall_width.at(3), WithinAbs(0.62, 0.02));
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
        CHECK_THAT(out.wall_width.at(1), WithinAbs(0.42, 0.02));
        CHECK_THAT(out.wall_width.at(2), WithinAbs(0.62, 0.02));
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
        if (by_object)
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
    SECTION("other infill or walls: refused, and right on a manual map")
    {
        const Nozzles strong{ {}, { "0.20mm Standard @BBL H2D", "0.20mm Balanced Strength @BBL H2D" }, {} };
        const Outcome out = slice(print, model, h2d_config(strong, 2, ""));
        CHECK_THAT(out.error, Contains("was sliced with the process of the left nozzle, but the automatic filament grouping prints it with the "
                                       "right nozzle, which has another process. Set the filament map to manual"));
        CHECK(slice(print, model, h2d_config(strong, 2, "2,1")).error == "");
    }
    SECTION("three filaments, one of them cut for the right nozzle: refused, and a manual map moves the values")
    {
        const auto region_values = [](const ConfigBase &config) {
            return dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_region_values"))->vserialize();
        };
        const Nozzles strong{ {}, { "0.20mm Standard @BBL H2D", "0.20mm Balanced Strength @BBL H2D" }, {} };
        add_box(model, 160., 3);
        const DynamicPrintConfig       cfg = h2d_config(strong, 3, "", false, { 1, 2, 1 });
        const std::vector<std::string> cut = region_values(cfg);
        REQUIRE(cut.size() == 3);
        REQUIRE(cut[0] != cut[1]);
        CHECK_THAT(slice(print, model, cfg).error, Contains("Filament 1 was sliced with the process of the left nozzle"));
        CHECK(slice(print, model, h2d_config(strong, 3, "2,1,2", false, { 1, 2, 1 })).error == "");
        CHECK(region_values(print.full_print_config()) == std::vector<std::string>{ cut[1], cut[0], cut[1] });
    }
    SECTION("three filaments, all cut for the left nozzle: not refused")
    {
        // The right nozzle's values are not known then, and a manual map would not bring them in either.
        const Nozzles strong{ {}, { "0.20mm Standard @BBL H2D", "0.20mm Balanced Strength @BBL H2D" }, {} };
        add_box(model, 160., 3);
        CHECK(slice(print, model, h2d_config(strong, 3, "", false, { 1, 1, 1 })).error == "");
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
