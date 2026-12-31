// The prime tower's pre-slice estimate (estimate_wipe_tower_footprint()) is what the app and the CLI fit the tower onto the
// bed with, so the tower generated at that position has to stay inside it. The Type 2 estimate used to spread the purge
// volume over the tower's area and came out up to 3 mm smaller than the rows WipeTower2 lays: a tower fitted to the back
// edge reached past the bed and the slice failed with "Prime Tower is partially outside the printable area".
#include <catch2/catch.hpp>

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

PresetBundle &vendor_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    if (auto it = bundles.find(vendor); it != bundles.end())
        return *it->second;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("towerfit_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *(bundles[vendor] = std::move(bundle));
}

struct Machine
{
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament;
    bool        bbl; // the Type 1 tower
};

const Machine X1C{ "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", true };
const Machine U1{ "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle", false };
const Machine K3{ "Creality", "Creality K3 0.4 nozzle", "0.20mm Standard @Creality K3 0.4 nozzle", "Hyper PLA @Creality K3 0.4 nozzle", false };

DynamicPrintConfig machine_config(const Machine &m, size_t filaments, const char *wall, double width)
{
    static const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043", "#E0D019" };
    PresetBundle &b = vendor_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    b.set_num_filaments((unsigned int) filaments, std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "wipe_tower_wall_type", wall },
        { "prime_tower_width", width },
        { "wipe_tower_x", 100 },
        { "wipe_tower_y", 120 },
        { "wipe_tower_rotation_angle", 0 },
        { "print_sequence", "by layer" },
        { "skirt_loops", 0 },
        { "brim_type", "no_brim" },
    });
    return cfg;
}

constexpr double OBJECT_HEIGHT = 4.;

// One 10 mm square block per filament along the front edge: every layer changes filament (filaments - 1) times.
void apply_plate(Print &print, Model &model, const Machine &m, const DynamicPrintConfig &cfg, size_t filaments)
{
    for (size_t i = 0; i < filaments; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "block" + std::to_string(i + 1);
        object->add_volume(make_cube(10., 10., OBJECT_HEIGHT));
        object->config.set("extruder", int(i + 1));
        object->add_instance()->set_offset(Vec3d(60. + 30. * double(i), 40., 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = m.bbl;
    print.apply(model, cfg);
    const StringObjectException error = print.validate();
    INFO(error.string);
    REQUIRE(error.string.empty());
    REQUIRE(print.has_wipe_tower());
    print.set_status_silent();
}

WipeTowerFootprint estimate(const DynamicPrintConfig &cfg, size_t filaments)
{
    std::vector<unsigned int> ids;
    for (unsigned int i = 0; i < filaments; ++i)
        ids.push_back(i);
    return estimate_wipe_tower_footprint(cfg, resolve_wipe_tower_type(cfg), ids, cfg.opt_float("layer_height"), OBJECT_HEIGHT);
}

// The brim is an offset of the rib wall, whose 2 mm fillets are 4.5 degree chords: the offset's corner at a chord's end lies
// brim x (1 / cos(2.25 deg) - 1) outside the brim width, 0.004 mm at a 5 mm brim.
constexpr double ROUNDING = 0.01;

// Slices the plate and checks the first layer the tower really gets, brim included, against the estimate's footprint at the
// same place. `fills_box`: also that the estimate is not larger than the tower needs.
void check_tower_inside_estimate(const Machine &m, const DynamicPrintConfig &cfg, int filaments, bool fills_box)
{
    REQUIRE(resolve_wipe_tower_type(cfg) == (m.bbl ? WipeTowerType::Type1 : WipeTowerType::Type2));
    Print print;
    Model model;
    apply_plate(print, model, m, cfg, size_t(filaments));
    REQUIRE_NOTHROW(print.process());
    REQUIRE(print.wipe_tower_data().wipe_tower_mesh_data.has_value());

    const Vec2d              anchor(100., 120.);
    const WipeTowerFootprint fp     = estimate(cfg, size_t(filaments));
    const Polygon            placed = placed_wipe_tower_footprint(cfg, fp, anchor);
    Polygon                  bottom = print.wipe_tower_data().wipe_tower_mesh_data->bottom; // brim included
    bottom.rotate(Geometry::deg2rad(wipe_tower_rotation_deg(cfg)));
    bottom.translate(Point::new_scale(anchor.x(), anchor.y()));

    const BoundingBox made = get_extents(bottom), reserved = get_extents(placed);
    const double      left  = unscaled(reserved.min.x() - made.min.x());
    const double      front = unscaled(reserved.min.y() - made.min.y());
    const double      right = unscaled(made.max.x() - reserved.max.x());
    const double      back  = unscaled(made.max.y() - reserved.max.y());
    // How far the tower reaches past the estimate on each side (negative: inside it).
    CAPTURE(left, front, right, back, fp.width, fp.depth, fp.brim_width);
    CHECK(left <= ROUNDING);
    CHECK(front <= ROUNDING);
    CHECK(right <= ROUNDING);
    CHECK(back <= ROUNDING);
    CHECK(diff(Polygons{ bottom }, offset(placed, float(scale_(ROUNDING)))).empty());
    // Nor does the estimate push a tower off a position it fits: a Type 2 rib tower fills the box (its ribs are cut by
    // the first layer's share of the tower height, which the estimate leaves out).
    if (fills_box) {
        CHECK(right >= -0.4);
        CHECK(back >= -0.4);
    }
}

} // namespace

TEST_CASE("The generated prime tower stays inside the estimate it is placed with", "[WipeTower][TowerEstimateFootprint]")
{
    const Machine    *machine   = GENERATE(&X1C, &U1, &K3);
    const std::string wall      = GENERATE("rectangle", "rib");
    const double      width     = GENERATE(30., 40., 60.);
    const int         filaments = GENERATE(2, 4);
    // A cyclic tool order changes to every filament on every layer, one change more than the default order.
    const std::string order     = GENERATE("default", "cyclic");
    if (machine->bbl && order == "cyclic")
        return; // a Type 1 tower's estimate counts every filament's purge as it is
    CAPTURE(machine->printer, wall, width, filaments, order);

    DynamicPrintConfig cfg = machine_config(*machine, size_t(filaments), wall.c_str(), width);
    cfg.set_deserialize_strict({ { "toolchange_ordering", order } });
    check_tower_inside_estimate(*machine, cfg, filaments, !machine->bbl && wall == "rib" && filaments == 4);
}

TEST_CASE("Without the rib fillet the prime tower stays inside its estimate", "[WipeTower][TowerEstimateFootprint]")
{
    // The ribs end in square corners. The brim's mitred corners reach up to sqrt(2) x its width past them.
    const Machine *machine   = GENERATE(&X1C, &U1, &K3);
    const double   width     = GENERATE(30., 40., 60.);
    const int      filaments = GENERATE(2, 4);
    CAPTURE(machine->printer, width, filaments);
    DynamicPrintConfig cfg = machine_config(*machine, size_t(filaments), "rib", width);
    const WipeTowerFootprint with_fillet = estimate(cfg, size_t(filaments));
    cfg.set_deserialize_strict({ { "wipe_tower_fillet_wall", "0" } });
    REQUIRE(with_fillet.brim_width > 1.);
    CHECK_THAT(estimate(cfg, size_t(filaments)).brim_width, Catch::Matchers::WithinAbs(std::sqrt(2.) * with_fillet.brim_width, 0.001));
    check_tower_inside_estimate(*machine, cfg, filaments, !machine->bbl && filaments == 4);
}

TEST_CASE("A turned prime tower stays inside its turned estimate", "[WipeTower][TowerEstimateFootprint]")
{
    const Machine    *machine = GENERATE(&U1, &K3);
    const std::string wall    = GENERATE("rectangle", "rib");
    const std::string fillet  = GENERATE("0", "1");
    CAPTURE(machine->printer, wall, fillet);
    DynamicPrintConfig cfg = machine_config(*machine, 4, wall.c_str(), 40.);
    cfg.set_deserialize_strict({ { "wipe_tower_fillet_wall", fillet }, { "wipe_tower_rotation_angle", 30 } });
    REQUIRE(wipe_tower_rotation_deg(cfg) == 30.);
    check_tower_inside_estimate(*machine, cfg, 4, false);
}

TEST_CASE("A prime tower fitted flush to the bed edge slices", "[WipeTower][TowerEstimateFootprint]")
{
    struct Case
    {
        const Machine *machine;
        const char    *wall;
        double         width;
        const char    *fillet = "1";
    };
    const Case c = GENERATE(Case{ &K3, "rib", 40. }, Case{ &K3, "rectangle", 40. }, Case{ &U1, "rib", 30. }, Case{ &U1, "rib", 40. },
                            Case{ &K3, "rib", 40., "0" }, Case{ &U1, "rib", 40., "0" });
    CAPTURE(c.machine->printer, c.wall, c.width, c.fillet);
    DynamicPrintConfig       cfg = machine_config(*c.machine, 4, c.wall, c.width);
    cfg.set_deserialize_strict({ { "wipe_tower_fillet_wall", c.fillet } });
    const WipeTowerFootprint fp  = estimate(cfg, 4);
    const BoundingBoxf       bed(cfg.option<ConfigOptionPoints>("printable_area")->values);
    const Vec2d              flush(bed.max.x() - fp.width - fp.brim_width - ROUNDING, bed.max.y() - fp.depth - fp.brim_width - ROUNDING);
    CAPTURE(flush.x(), flush.y(), fp.width, fp.depth, fp.brim_width);
    {
        cfg.set_deserialize_strict({ { "wipe_tower_x", flush.x() }, { "wipe_tower_y", flush.y() } });
        Print print;
        Model model;
        apply_plate(print, model, *c.machine, cfg, 4);
        CHECK_NOTHROW(print.process());
    }
    {
        // 1 mm further back the brim leaves the bed, and the check after generating says so.
        cfg.set_deserialize_strict({ { "wipe_tower_y", flush.y() + 1. } });
        Print print;
        Model model;
        apply_plate(print, model, *c.machine, cfg, 4);
        CHECK_THROWS_WITH(print.process(), Catch::Contains("partially outside the printable area"));
    }
}

TEST_CASE("The positions the old estimate stored off the bed no longer fit the estimate", "[WipeTower][TowerEstimateFootprint]")
{
    // The y the app stored for a four-filament tower fitted to the back edge, WIPE_TOWER_MARGIN inside it.
    const auto back = [](const Machine &m, const char *wall, double width, double y) {
        const WipeTowerFootprint fp = estimate(machine_config(m, 4, wall, width), 4);
        return y + fp.depth + fp.brim_width;
    };
    CHECK(back(K3, "rib", 40., 218.506) > 260.);
    CHECK(back(K3, "rectangle", 40., 235.80) > 260.);
    CHECK(back(U1, "rib", 40., 230.5385) > 271.);
}
