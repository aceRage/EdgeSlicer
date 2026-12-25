#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/GCode/ExtruderReachCheck.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

// Plates whose support, brim or skirt ends up where the nozzle that prints it cannot reach (H2D: the left nozzle
// reaches X 0..325, the right one X 25..350). The objects themselves are fine, so no check before slicing stops them;
// the finished G-code does. tests/recipes_h2d_grouping_faults.md, 2a to 2c.

namespace {

PresetBundle &reach_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("reachcheck_%%%%-%%%%");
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

DynamicPrintConfig two_filaments(const std::string &printer, const std::string &process, const std::string &filament)
{
    PresetBundle &b = reach_bundle();
    REQUIRE(b.printers.select_preset_by_name(printer, true));
    REQUIRE(b.prints.select_preset_by_name(process, true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.filament_presets = { filament };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = { filament, filament };
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. }, { "wipe_tower_y", 250. }, { "brim_type", "no_brim" }, { "skirt_loops", 0 } });
    return cfg;
}

DynamicPrintConfig h2d_config()
{
    return two_filaments("Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
}

void set_map(DynamicPrintConfig &cfg, const std::string &map)
{
    if (!map.empty())
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", map } });
}

TriangleMesh box(double x, double y, double z, double sx, double sy, double sz)
{
    TriangleMesh mesh = make_cube(sx, sy, sz);
    mesh.translate(float(x), float(y), float(z));
    return mesh;
}

// The mesh keeps its place: its corner is where the test puts it on the plate.
void add_object(Model &model, const std::string &name, const TriangleMesh &mesh, int filament)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(mesh);
    object->volumes.front()->name = name;
    object->config.set("extruder", filament);
    object->add_instance();
}

// 2a: a post with a roof over the left strip (filament 1) and a block (filament 2). Filament 2's nozzle starts the
// support layers it shares, so it lays support in the strip.
void support_plate(Model &model)
{
    TriangleMesh post = box(4, 150, 0, 6, 16, 5);
    post.merge(box(8, 150, 4, 16, 16, 1));
    add_object(model, "post", post, 1);
    add_object(model, "block", box(100, 150, 0, 16, 16, 5), 2);
}
using Settings = std::vector<std::pair<std::string, std::string>>;
const Settings SUPPORT{ { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_threshold_angle", "30" } };

// 2b: a brim that reaches into the left strip.
void brim_plate(Model &model)
{
    add_object(model, "near_strip", box(28, 150, 0, 16, 16, 2), 1);
    add_object(model, "block", box(100, 150, 0, 16, 16, 2), 2);
}
const Settings BRIM{ { "brim_type", "outer_only" }, { "brim_width", "8" } };

// 2c: one skirt round objects in both strips.
void skirt_plate(Model &model)
{
    add_object(model, "left_block", box(4, 150, 0, 16, 16, 2), 1);
    add_object(model, "right_block", box(330, 150, 0, 16, 16, 2), 2);
}
const Settings SKIRT{ { "skirt_loops", "2" }, { "skirt_distance", "2" } };

struct Outcome
{
    std::string          error; // empty = exported
    size_t               object_id = 0;
    bool                 file_left = false;
    // Not copyable itself.
    std::shared_ptr<GCodeProcessorResult> result = std::make_shared<GCodeProcessorResult>();
};

Outcome export_plate(Print &print, Model &model, DynamicPrintConfig cfg, const Settings &settings,
                     const std::string &map, const Vec3d &origin = Vec3d::Zero())
{
    for (const auto &[key, value] : settings)
        cfg.set_deserialize_strict(key, value);
    set_map(cfg, map);
    for (ModelObject *object : model.objects)
        for (ModelInstance *instance : object->instances)
            instance->set_offset(instance->get_offset() + origin);
    print.is_BBL_printer() = true;
    print.set_plate_origin(origin);
    print.apply(model, cfg);
    print.set_status_silent();
    REQUIRE(print.validate().string.empty()); // nothing before slicing stops these plates
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("reach_%%%%-%%%%.gcode");
    Outcome                       out;
    try {
        print.process();
        print.export_gcode(path.string(), out.result.get(), nullptr);
    } catch (const SlicingError &ex) {
        out.error     = ex.what();
        out.object_id = ex.objectId();
    }
    out.file_left = boost::filesystem::exists(path) || boost::filesystem::exists(path.string() + ".tmp");
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
    return out;
}

using Catch::Matchers::Contains;

} // namespace

TEST_CASE("H2D: support laid where its nozzle cannot reach stops the export", "[ExtruderReachCheck][GCode]")
{
    const std::string map = GENERATE(std::string(), std::string("1,2")); // automatic (it picks 1,2 as well) and manual
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Print print;
        Model model;
        support_plate(model);
        const Outcome out = export_plate(print, model, h2d_config(), SUPPORT, map);
        CHECK_THAT(out.error, Contains("Filament 2 is assigned to the right nozzle, but part of the support of post is outside what that nozzle "
                                       "can reach (X:25-350, Y:0-320, Z:0-325)"));
        CHECK_THAT(out.error, !Contains("\n")); // one reason, one line
        CHECK(out.object_id == print.objects().front()->id().id);
        CHECK_FALSE(out.file_left);
        CHECK(out.result->moves.empty());
    }
}

TEST_CASE("H2D: brim laid where its nozzle cannot reach stops the export on any plate", "[ExtruderReachCheck][GCode]")
{
    const std::string map = GENERATE(std::string(), std::string("2,1"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        std::string first_plate;
        for (const Vec3d &origin : { Vec3d(0., 0., 0.), Vec3d(420., -384., 0.) }) {
            Print print;
            Model model;
            brim_plate(model);
            const Outcome out = export_plate(print, model, h2d_config(), BRIM, map, origin);
            CHECK_THAT(out.error, Contains("Filament 1 is assigned to the right nozzle, but part of the brim of near_strip is outside"));
            CHECK_FALSE(out.file_left);
            if (first_plate.empty())
                first_plate = out.error;
            else
                CHECK(out.error == first_plate); // the numbers are the plate's own
        }
    }
}

TEST_CASE("H2D: a skirt its nozzle cannot reach stops the export", "[ExtruderReachCheck][GCode]")
{
    const std::string map = GENERATE(std::string(), std::string("1,2"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Print print;
        Model model;
        skirt_plate(model);
        const Outcome out = export_plate(print, model, h2d_config(), SKIRT, map);
        CHECK_THAT(out.error, Contains("Filament 1 is assigned to the left nozzle, but part of the skirt is outside"));
        CHECK_THAT(out.error, Contains("set the skirt type to Per object"));
        CHECK_FALSE(out.file_left);
    }
}

TEST_CASE("H2D: the same plates export when every nozzle reaches what it prints", "[ExtruderReachCheck][GCode]")
{
    const Vec3d origin = GENERATE(Vec3d(0., 0., 0.), Vec3d(420., -384., 0.));
    DYNAMIC_SECTION("plate at " << origin.x() << ", " << origin.y())
    {
        const auto passes = [&origin](void (*plate)(Model &), const Settings &settings, const std::string &map) {
            Print print;
            Model model;
            plate(model);
            const Outcome out = export_plate(print, model, h2d_config(), settings, map, origin);
            CHECK(out.error == "");
            CHECK(out.file_left);
            CHECK(extruder_reach_check_applies(print));
        };
        passes(support_plate, SUPPORT, "1,1");
        passes(brim_plate, BRIM, "1,2");
        passes(skirt_plate, { { "skirt_loops", "2" }, { "skirt_distance", "2" }, { "skirt_type", "perobject" } }, "1,2");
    }
}

TEST_CASE("H2D: a line in the filament change G-code is not the print's", "[ExtruderReachCheck][GCode]")
{
    // The right nozzle wipes at X 5, in the strip it does not print in, at every change.
    DynamicPrintConfig cfg = h2d_config();
    cfg.option<ConfigOptionString>("change_filament_gcode", true)->value += "\nG1 X5 Y5 F6000\nG1 X5 Y15 E1 F600 ; REACHTEST\nG1 X60 Y60 F6000\n";
    const bool tower = GENERATE(true, false);
    cfg.set_deserialize_strict("enable_prime_tower", tower ? "1" : "0");
    DYNAMIC_SECTION((tower ? "prime tower" : "no prime tower"))
    {
        Print print;
        Model model;
        brim_plate(model);
        const Outcome out = export_plate(print, model, cfg, {}, "1,2");
        CHECK(out.error == "");
        size_t lines = 0;
        for (const GCodeProcessorResult::MoveVertex &m : out.result->moves)
            lines += m.type == EMoveType::Extrude && m.custom_gcode;
        CHECK(lines > 0);
    }
}

TEST_CASE("The reach check runs on every dual-nozzle Bambu preset and nowhere else", "[ExtruderReachCheck]")
{
    PresetBundle &b       = reach_bundle();
    size_t        applies = 0, single = 0;
    for (const Preset &printer : b.printers.get_presets()) {
        if (!printer.is_system || printer.config.opt_string("printer_model").empty())
            continue;
        const std::string model = printer.config.opt_string("printer_model");
        const bool        dual  = model == "Bambu Lab H2D" || model == "Bambu Lab H2D Pro" || model == "Bambu Lab H2C" || model == "Bambu Lab X2D";
        Print             print;
        Model             empty;
        DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        cfg.apply(printer.config, true);
        print.is_BBL_printer() = true;
        add_object(empty, "cube", box(100, 100, 0, 10, 10, 1), 1);
        print.apply(empty, cfg);
        INFO(printer.name);
        CHECK(extruder_reach_check_applies(print) == dual);
        (dual ? applies : single) += 1;
    }
    CHECK(applies == 16);
    CHECK(single > 20);
}
