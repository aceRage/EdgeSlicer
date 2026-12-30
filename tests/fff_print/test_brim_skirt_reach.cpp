#include <catch2/catch.hpp>

#include "libslic3r/BrimSkirtReach.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

// Brims and skirts of the dual-nozzle Bambu printers, laid by a nozzle that reaches them (BrimSkirtReach.hpp). H2D: the
// left nozzle reaches X 0..325, the right one X 25..350. tests/recipes_h2d_grouping_faults.md, 2b and 2c. What each
// nozzle lays is read back from the finished G-code.

namespace {

PresetBundle &bbl_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("brimreach_%%%%-%%%%");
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

struct Machine
{
    std::string name;
    std::string printer;
    std::string process;
    std::string filament;
    // The first millimetre of the bed the right nozzle reaches, and the last one the left nozzle reaches.
    double      right_from;
    double      left_to;
    double      bed;
};

const Machine H2D{ "H2D", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", 25., 325., 350. };
const Machine H2DP{ "H2D Pro", "Bambu Lab H2D Pro 0.4 nozzle", "0.20mm Standard @BBL H2DP", "Bambu PLA Basic @BBL H2DP", 25., 325., 350. };
const Machine H2C{ "H2C", "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C", 25., 325., 330. };
const Machine X2D{ "X2D", "Bambu Lab X2D 0.4 nozzle", "0.20mm Standard @BBL X2D", "Bambu PLA Basic @BBL X2D 0.4 nozzle", 20.5, 256., 256. };

using Settings = std::vector<std::pair<std::string, std::string>>;

DynamicPrintConfig two_filaments(const Machine &machine, const Settings &settings, const std::string &map)
{
    PresetBundle &b = bbl_bundle();
    REQUIRE(b.printers.select_preset_by_name(machine.printer, true));
    REQUIRE(b.prints.select_preset_by_name(machine.process, true));
    REQUIRE(b.filaments.select_preset_by_name(machine.filament, true));
    b.filament_presets = { machine.filament };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = { machine.filament, machine.filament };
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. }, { "wipe_tower_y", machine.bed > 300. ? 250. : 200. },
                                 { "brim_type", "no_brim" }, { "skirt_loops", 0 } });
    for (const auto &[key, value] : settings)
        cfg.set_deserialize_strict(key, value);
    if (!map.empty())
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", map } });
    return cfg;
}

// The mesh keeps its place: its corner is where the test puts it on the plate.
ModelObject *add_box(Model &model, const std::string &name, double x, double height, int filament, double y = 120., double side = 16.)
{
    TriangleMesh mesh = make_cube(side, side, height);
    mesh.translate(float(x), float(y), 0.f);
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(mesh);
    object->volumes.front()->name = name;
    object->config.set("extruder", filament);
    object->add_instance();
    return object;
}

// 2b: filament 1 stands 3 mm right of the strip only the left nozzle reaches; its 8 mm brim goes into the strip.
void brim_plate(Model &model, const Machine &machine)
{
    add_box(model, "near_strip", machine.right_from + 3., 2., 1);
    add_box(model, "block", 100., 2., 2);
}
const Settings BRIM{ { "brim_type", "outer_only" }, { "brim_width", "8" } };

// 2c: one skirt round objects in both strips.
void skirt_plate(Model &model, const Machine &machine, double left_height = 2., double right_height = 2.)
{
    add_box(model, "left_block", 4., left_height, 1);
    add_box(model, "right_block", machine.bed - 20., right_height, 2);
}
const Settings SKIRT{ { "skirt_loops", "2" }, { "skirt_distance", "2" } };

// What one filament laid, plate-local, mm.
struct Range
{
    double lo = 1e9, hi = -1e9;
    void   add(double x)
    {
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    }
    bool any() const { return lo <= hi; }
};

struct Outcome
{
    // By the filament (0-based) that laid it.
    std::map<int, Range>     brim, skirt;
    std::set<int>            skirt_layers;
    double                   brim_length = 0., skirt_length = 0.;
    // The furthest an extrusion of any part of the print lies outside the reach of its nozzle, mm.
    double                   outside = 0.;
    std::vector<int>         map; // 1-based, as printed
    std::vector<std::string> notices;
};

Outcome export_plate(Print &print, Model &model, DynamicPrintConfig cfg, const Vec3d &origin = Vec3d::Zero())
{
    for (ModelObject *object : model.objects)
        for (ModelInstance *instance : object->instances)
            instance->set_offset(instance->get_offset() + origin);
    print.is_BBL_printer() = true;
    print.set_plate_origin(origin);
    print.apply(model, cfg);
    print.set_status_silent();
    REQUIRE(print.validate().string == "");
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("brimreach_%%%%-%%%%.gcode");
    GCodeProcessorResult          result;
    print.process();
    print.export_gcode(path.string(), &result, nullptr);
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);

    Outcome out;
    REQUIRE(print.get_layered_nozzle_group_result() != nullptr);
    out.map = print.get_layered_nozzle_group_result()->get_extruder_map(false);
    std::vector<BoundingBoxf> reach;
    for (const Polygons &area : print.get_extruder_areas().printable) {
        const BoundingBox box = get_extents(area);
        reach.emplace_back(unscale(box.min), unscale(box.max));
    }
    REQUIRE(reach.size() == 2);
    Vec2d last  = Vec2d::Zero();
    bool  known = false;
    for (const GCodeProcessorResult::MoveVertex &move : result.moves) {
        if (move.actual_speed_point || move.type == EMoveType::Seam)
            continue;
        const Vec2d at(double(move.position.x()) - origin.x(), double(move.position.y()) - origin.y());
        const bool  part = move.type == EMoveType::Extrude && !move.prepare_stage && move.extrusion_role != erCustom &&
                          move.extrusion_role != erWipeTower && move.extrusion_role != erNone;
        if (part && known) {
            const int           filament = int(move.extruder_id);
            const BoundingBoxf &box      = reach[size_t(std::max(0, out.map[size_t(filament)] - 1))];
            for (const Vec2d &p : { last, at }) {
                out.outside = std::max({ out.outside, box.min.x() - p.x(), p.x() - box.max.x(), box.min.y() - p.y(), p.y() - box.max.y() });
                if (move.extrusion_role == erBrim)
                    out.brim[filament].add(p.x());
                if (move.extrusion_role == erSkirt)
                    out.skirt[filament].add(p.x());
            }
            if (move.extrusion_role == erBrim)
                out.brim_length += (at - last).norm();
            if (move.extrusion_role == erSkirt) {
                out.skirt_length += (at - last).norm();
                out.skirt_layers.insert(int(std::lround(double(move.position.z()) * 100.)));
            }
        }
        last  = at;
        known = true;
    }
    for (const PrintStep step : { psSkirtBrim, psGCodeExport })
        for (const PrintStateBase::Warning &w : print.step_state_with_warnings(step).warnings)
            if (w.current && (w.message_id == PrintStateBase::SlicingSkirtPerObjectForReach || w.message_id == PrintStateBase::SlicingBrimCutToReach ||
                              w.message_id == PrintStateBase::SlicingSkirtCutToReach))
                out.notices.push_back(w.message);
    return out;
}

const std::string SPLIT_NOTICE = "Skirt laid per object: no nozzle reaches around the whole plate.";
const std::string CUT_BRIM     = "Brim of near_strip shortened at the edge of the right nozzle's reach.";
const std::string CUT_SKIRT    = "Skirt shortened at the edge of the right nozzle's reach.";

using Notices = std::vector<std::string>;
using Catch::Matchers::WithinAbs;

} // namespace

TEST_CASE("Dual nozzle: an automatic map lays a brim with a nozzle that reaches it", "[BrimSkirtReach][GCode]")
{
    for (const Machine &machine : { H2D, H2DP, H2C, X2D })
        for (const Vec3d &origin : { Vec3d(0., 0., 0.), Vec3d(420., -384., 0.) })
            DYNAMIC_SECTION(machine.name << ", plate at " << origin.x() << ", " << origin.y())
            {
                Print print;
                Model model;
                brim_plate(model, machine);
                const Outcome out = export_plate(print, model, two_filaments(machine, BRIM, ""), origin);
                CHECK(out.notices == Notices{});
                CHECK(out.outside < 0.1);
                CHECK(out.map[0] == 1);
                REQUIRE(out.brim.count(0) == 1);
                // The whole brim: 8 mm on either side, less half a line.
                CHECK_THAT(out.brim.at(0).lo, WithinAbs(machine.right_from + 3. - 8. + 0.4, 0.5));
                CHECK_THAT(out.brim.at(0).hi, WithinAbs(machine.right_from + 3. + 16. + 8. - 0.4, 0.5));
            }
}

TEST_CASE("Dual nozzle: a manual map keeps its nozzles and the brim is cut", "[BrimSkirtReach][GCode]")
{
    for (const Machine &machine : { H2D, H2DP, H2C, X2D })
        for (const Vec3d &origin : { Vec3d(0., 0., 0.), Vec3d(420., -384., 0.) })
            DYNAMIC_SECTION(machine.name << ", plate at " << origin.x() << ", " << origin.y())
            {
                Print print;
                Model model;
                brim_plate(model, machine);
                const Outcome out = export_plate(print, model, two_filaments(machine, BRIM, "2,1"), origin);
                CHECK(out.notices == Notices{ CUT_BRIM });
                CHECK(out.map == std::vector<int>{ 2, 1 });
                CHECK(print.config().filament_map.values == std::vector<int>{ 2, 1 });
                CHECK(out.outside < 0.1);
                REQUIRE(out.brim.count(0) == 1);
                CHECK(out.brim.at(0).lo >= machine.right_from);
                CHECK(out.brim.at(0).lo < machine.right_from + 1.);
                // Only that side is cut.
                CHECK_THAT(out.brim.at(0).hi, WithinAbs(machine.right_from + 3. + 16. + 8. - 0.4, 0.5));
            }
}

TEST_CASE("Dual nozzle: no nozzle reaches round the plate, so the skirt goes round each object", "[BrimSkirtReach][GCode]")
{
    for (const Machine &machine : { H2D, H2DP, H2C })
        for (const std::string &map : { std::string(), std::string("1,2") })
            for (const Vec3d &origin : { Vec3d(0., 0., 0.), Vec3d(420., -384., 0.) })
                DYNAMIC_SECTION(machine.name << (map.empty() ? ", automatic map" : ", manual map") << ", plate at " << origin.x() << ", " << origin.y())
                {
                    Print print;
                    Model model;
                    skirt_plate(model, machine);
                    const Outcome out = export_plate(print, model, two_filaments(machine, SKIRT, map), origin);
                    CHECK(out.notices == Notices{ SPLIT_NOTICE });
                    CHECK(out.outside < 0.1);
                    CHECK(out.map == std::vector<int>{ 1, 2 });
                    CHECK(print.skirt_per_object());
                    REQUIRE(out.skirt.count(0) == 1);
                    REQUIRE(out.skirt.count(1) == 1);
                    CHECK(out.skirt.at(0).lo > 0.);
                    CHECK(out.skirt.at(0).hi < 30.);
                    CHECK(out.skirt.at(1).lo > machine.bed - 30.);
                    CHECK(out.skirt.at(1).hi < machine.bed);
                }
}

TEST_CASE("Dual nozzle: a filament whose nozzle reaches the whole skirt lays it", "[BrimSkirtReach][GCode]")
{
    // Only the left nozzle reaches round both. Whichever filament the layer starts with, one of the two maps gives it
    // the right nozzle.
    for (const Machine &machine : { H2D, X2D })
        for (const bool left_first : { true, false })
            DYNAMIC_SECTION(machine.name << (left_first ? ", filament 1 left" : ", filament 2 left"))
            {
                Print print;
                Model model;
                add_box(model, "in_strip", 4., 2., left_first ? 1 : 2);
                add_box(model, "block", 100., 2., left_first ? 2 : 1);
                const Outcome out = export_plate(print, model, two_filaments(machine, SKIRT, left_first ? "1,2" : "2,1"));
                CHECK(out.notices == Notices{});
                CHECK(out.outside < 0.1);
                CHECK_FALSE(print.skirt_per_object());
                REQUIRE(out.skirt.size() == 1);
                CHECK(out.skirt.begin()->first == (left_first ? 0 : 1));
                CHECK(out.skirt.begin()->second.lo < 4.);
                CHECK(out.skirt.begin()->second.hi > 116.);
            }
}

TEST_CASE("H2D: a skirt round one object is cut at the edge of its nozzle's reach", "[BrimSkirtReach][GCode]")
{
    const Settings skirt{ { "skirt_loops", "2" }, { "skirt_distance", "5" } };
    SECTION("per object")
    {
        Print    print;
        Model    model;
        Settings settings = skirt;
        settings.emplace_back("skirt_type", "perobject");
        brim_plate(model, H2D);
        const Outcome out = export_plate(print, model, two_filaments(H2D, settings, "2,1"));
        CHECK(out.notices == Notices{ CUT_SKIRT });
        CHECK(out.outside < 0.1);
        REQUIRE(out.skirt.count(0) == 1);
        CHECK(out.skirt.at(0).lo >= 25.);
        CHECK(out.skirt.at(0).lo < 26.);
        CHECK(out.skirt.at(0).hi > 49.);
        CHECK(out.skirt.count(1) == 1);
    }
    SECTION("combined round one object")
    {
        Print print;
        Model model;
        add_box(model, "near_strip", 28., 2., 1);
        const Outcome out = export_plate(print, model, two_filaments(H2D, skirt, "2,1"));
        CHECK(out.notices == Notices{ CUT_SKIRT });
        CHECK_FALSE(print.skirt_per_object());
        CHECK(out.outside < 0.1);
        REQUIRE(out.skirt.count(0) == 1);
        CHECK(out.skirt.at(0).lo >= 25.);
        CHECK(out.skirt.at(0).hi > 49.);
    }
    SECTION("combined, printing by object")
    {
        Print    print;
        Model    model;
        Settings settings = SKIRT;
        settings.emplace_back("print_sequence", "by object");
        skirt_plate(model, H2D);
        const Outcome out = export_plate(print, model, two_filaments(H2D, settings, "1,2"));
        CHECK(out.outside < 0.1);
        CHECK_FALSE(print.skirt_per_object());
        REQUIRE(out.notices.size() == 1);
        CHECK(out.notices.front() != SPLIT_NOTICE);
        CHECK(out.skirt.size() == 1);
    }
}

TEST_CASE("H2D: a draft shield stays within reach on every layer", "[BrimSkirtReach][GCode]")
{
    const bool one_loop = GENERATE(false, true);
    Settings   shield   = SKIRT;
    shield.emplace_back("draft_shield", "enabled");
    shield.emplace_back("single_loop_draft_shield", one_loop ? "1" : "0");
    DYNAMIC_SECTION((one_loop ? "one loop above the first layer, " : "every loop, ") << "objects in both strips")
    {
        Print print;
        Model model;
        skirt_plate(model, H2D);
        const Outcome out = export_plate(print, model, two_filaments(H2D, shield, "1,2"));
        CHECK(out.notices == Notices{ SPLIT_NOTICE });
        CHECK(out.outside < 0.1);
        CHECK(out.skirt.size() == 2);
        CHECK(out.skirt_layers.size() == 10);
    }
    DYNAMIC_SECTION((one_loop ? "one loop above the first layer, " : "every loop, ") << "only the first layers have a nozzle that reaches it")
    {
        // The right nozzle reaches round both, but only the left one still prints above 2 mm.
        Print print;
        Model model;
        add_box(model, "tall", 100., 4., 1);
        add_box(model, "short", 330., 2., 2);
        const Outcome out = export_plate(print, model, two_filaments(H2D, shield, "1,2"));
        CHECK(out.notices == Notices{ SPLIT_NOTICE });
        CHECK(out.outside < 0.1);
        CHECK(out.skirt.size() == 2);
        CHECK(out.skirt_layers.size() == 20);
    }
    DYNAMIC_SECTION((one_loop ? "one loop above the first layer, " : "every loop, ") << "one nozzle reaches it on every layer")
    {
        Print print;
        Model model;
        add_box(model, "tall", 4., 4., 1);
        add_box(model, "short", 100., 2., 2);
        const Outcome out = export_plate(print, model, two_filaments(H2D, shield, "1,2"));
        CHECK(out.notices == Notices{});
        CHECK(out.outside < 0.1);
        CHECK_FALSE(print.skirt_per_object());
        CHECK(out.skirt.size() == 1);
        CHECK(out.skirt.count(0) == 1);
        CHECK(out.skirt_layers.size() == 20);
    }
}

TEST_CASE("H2D: every kind of brim is cut at the edge of its nozzle's reach", "[BrimSkirtReach][GCode]")
{
    struct Kind
    {
        std::string name;
        Settings    settings;
        bool        cut; // false: it does not reach into the strip
    };
    const std::vector<Kind> kinds{
        { "outer and inner", { { "brim_type", "outer_and_inner" }, { "brim_width", "8" } }, true },
        { "inner only", { { "brim_type", "inner_only" }, { "brim_width", "8" } }, false },
        { "narrow", { { "brim_type", "outer_only" }, { "brim_width", "2" } }, false },
        { "ears", { { "brim_type", "brim_ears" }, { "brim_width", "8" } }, true },
        { "painted", { { "brim_type", "painted" } }, true },
        { "combined brims", { { "brim_type", "outer_only" }, { "brim_width", "8" }, { "combine_brims", "1" } }, true },
        { "nearest wall", { { "brim_type", "outer_only" }, { "brim_width", "8" }, { "brim_filament_source", "nearest_wall" } }, true },
        { "chosen brim filament", { { "brim_type", "outer_only" }, { "brim_width", "8" }, { "brim_filament_id", "1" } }, true },
        { "by object", { { "brim_type", "outer_only" }, { "brim_width", "8" }, { "print_sequence", "by object" } }, true },
    };
    for (const Kind &kind : kinds)
        DYNAMIC_SECTION(kind.name)
        {
            Print        print;
            Model        model;
            ModelObject *near_strip = add_box(model, "near_strip", 28., 2., 1);
            add_box(model, "block", 200., 2., 2);
            near_strip->brim_points.emplace_back(28.f, 128.f, -0.01f, 6.f);
            const Outcome out = export_plate(print, model, two_filaments(H2D, kind.settings, "2,1"));
            CHECK(out.map == std::vector<int>{ 2, 1 });
            CHECK(out.outside < 0.1);
            CHECK(out.notices == (kind.cut ? Notices{ CUT_BRIM } : Notices{}));
            if (kind.name != "inner only") { // a box has no inner contour
                REQUIRE(out.brim.count(0) == 1);
                CHECK(out.brim.at(0).lo >= 25.);
                CHECK(out.brim_length > 50.);
            }
        }
}

TEST_CASE("H2D: an object's brim and skirt are laid by its own nozzle, with and without a prime tower", "[BrimSkirtReach][GCode][Regression]")
{
    // "in_strip" stands where only the left nozzle reaches, "block" prints with the right one and comes first.
    const bool     tower = GENERATE(false, true);
    const bool     skirt = GENERATE(false, true);
    DYNAMIC_SECTION((tower ? "tower" : "no tower") << (skirt ? ", skirt per object" : ", brim"))
    {
        Print print;
        Model model;
        add_box(model, "block", 100., 2., 1);
        add_box(model, "in_strip", 12., 2., 2);
        Settings settings = skirt ? Settings{ { "skirt_type", "perobject" }, { "skirt_loops", "2" }, { "skirt_distance", "5" } } : BRIM;
        settings.emplace_back("enable_prime_tower", tower ? "1" : "0");
        const Outcome out = export_plate(print, model, two_filaments(H2D, settings, "2,1"));
        CHECK(out.notices == Notices{});
        CHECK(out.outside < 0.1);
        const std::map<int, Range> &laid = skirt ? out.skirt : out.brim;
        REQUIRE(laid.count(0) == 1);
        REQUIRE(laid.count(1) == 1);
        CHECK(laid.at(0).lo > 80.);
        CHECK(laid.at(1).lo < 8.);
        CHECK(laid.at(1).hi > 30.);
        CHECK(laid.at(1).hi < 40.);
    }
}

TEST_CASE("H2D: an object on a raft has no brim to cut", "[BrimSkirtReach][GCode]")
{
    Settings settings = BRIM;
    settings.insert(settings.end(), { { "raft_layers", "2" }, { "raft_expansion", "0" }, { "raft_first_layer_expansion", "0" },
                                      { "support_filament", "1" }, { "support_interface_filament", "1" } });
    Print print;
    Model model;
    brim_plate(model, H2D);
    const Outcome out = export_plate(print, model, two_filaments(H2D, settings, "2,1"));
    CHECK(out.notices == Notices{});
    CHECK(out.brim.empty());
    CHECK(out.outside < 0.1);
}

TEST_CASE("H2D: supports have no brim of their own, so they change nothing", "[BrimSkirtReach][GCode]")
{
    // The roof of near_strip starts 8 mm right of the strip. The brim goes round the column under it only.
    Settings settings = BRIM;
    settings.insert(settings.end(), { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_filament", "1" },
                                      { "support_interface_filament", "1" }, { "flush_into_support", "0" } });
    for (const bool manual : { false, true })
        DYNAMIC_SECTION((manual ? "manual map" : "automatic map"))
        {
            Print        print;
            Model        model;
            TriangleMesh mesh = make_cube(16., 16., 10.);
            mesh.translate(65.f, 120.f, 0.f);
            TriangleMesh roof = make_cube(48., 16., 2.);
            roof.translate(33.f, 120.f, 10.f);
            mesh.merge(roof);
            ModelObject *object = model.add_object();
            object->name        = "near_strip";
            object->add_volume(mesh);
            object->config.set("extruder", 1);
            object->add_instance();
            add_box(model, "block", 200., 2., 2);
            const Outcome out = export_plate(print, model, two_filaments(H2D, settings, manual ? "2,1" : ""));
            CHECK(out.map == std::vector<int>{ 2, 1 });
            CHECK(out.notices == Notices{});
            CHECK(out.outside < 0.1);
            REQUIRE(out.brim.count(0) == 1);
            CHECK(out.brim.at(0).lo > 50.);
        }
}

TEST_CASE("H2D: brims merged across objects are cut as one", "[BrimSkirtReach][GCode]")
{
    Print print;
    Model model;
    add_box(model, "near_strip", 28., 2., 1);
    add_box(model, "neighbour", 28., 2., 1, 142.);
    add_box(model, "block", 200., 2., 2);
    Settings settings = BRIM;
    settings.emplace_back("combine_brims", "1");
    const Outcome out = export_plate(print, model, two_filaments(H2D, settings, "2,1"));
    CHECK(out.outside < 0.1);
    CHECK(out.notices == Notices{ "Brim of near_strip, neighbour shortened at the edge of the right nozzle's reach." });
    REQUIRE(out.brim.count(0) == 1);
    CHECK(out.brim.at(0).lo >= 25.);
}

TEST_CASE("H2D: a brim within reach does not change the automatic map", "[BrimSkirtReach][GCode]")
{
    const auto map_with = [](const Settings &settings, double x) {
        Print        print;
        Model        model;
        ModelObject *near_strip = add_box(model, "near_strip", x, 2., 1);
        add_box(model, "block", 100., 2., 2);
        near_strip->brim_points.emplace_back(float(x) + 16.f, 128.f, -0.01f, 8.f);
        const Outcome out = export_plate(print, model, two_filaments(H2D, settings, ""));
        CHECK(out.notices == Notices{});
        CHECK(out.outside < 0.1);
        return out.map;
    };
    // The plate the brim steers: without one the map gives the right nozzle to filament 1.
    const std::vector<int> plain = map_with({}, 28.);
    CHECK(plain == std::vector<int>{ 2, 1 });
    CHECK(map_with(BRIM, 28.) == std::vector<int>{ 1, 2 });

    // Brims the outline grown by the width would put in the strip, and that do not go there.
    const std::vector<std::pair<std::string, Settings>> same{
        { "narrow", { { "brim_type", "outer_only" }, { "brim_width", "2.5" } } },
        { "no inner contour", { { "brim_type", "inner_only" }, { "brim_width", "8" } } },
        { "painted on the far side", { { "brim_type", "painted" }, { "brim_width", "8" } } },
        { "no ear sharp enough", { { "brim_type", "brim_ears" }, { "brim_width", "8" }, { "brim_ears_max_angle", "60" } } },
    };
    for (const auto &[name, settings] : same) {
        INFO(name);
        CHECK(map_with(settings, 28.) == plain);
    }
    CHECK(map_with(BRIM, 33.) == plain);
}

TEST_CASE("H2D: moving an object so that its brim leaves reach makes the automatic map again", "[BrimSkirtReach][GCode]")
{
    Print print;
    Model model;
    add_box(model, "near_strip", 60., 2., 1);
    add_box(model, "block", 100., 2., 2);
    const DynamicPrintConfig cfg = two_filaments(H2D, BRIM, "");
    CHECK(export_plate(print, model, cfg).map == std::vector<int>{ 2, 1 });
    model.objects.front()->instances.front()->set_offset(Vec3d(-32., 0., 0.));
    const Outcome moved = export_plate(print, model, cfg);
    CHECK(moved.map == std::vector<int>{ 1, 2 });
    CHECK(moved.notices == Notices{});
    CHECK(moved.outside < 0.1);
    model.objects.front()->instances.front()->set_offset(Vec3d(0., 0., 0.));
    CHECK(export_plate(print, model, cfg).map == std::vector<int>{ 2, 1 });
}

TEST_CASE("H2D: a brim no map helps is cut and the objects keep their nozzles", "[BrimSkirtReach][GCode]")
{
    // One filament, objects near both strips: either nozzle misses one of the brims.
    Print print;
    Model model;
    add_box(model, "near_strip", 28., 2., 1);
    add_box(model, "near_right", 306., 2., 1);
    const Outcome out = export_plate(print, model, two_filaments(H2D, BRIM, ""));
    CHECK(out.outside < 0.1);
    REQUIRE(out.notices.size() == 1);
    CHECK(out.notices.front() == (out.map[0] == 2 ? CUT_BRIM : "Brim of near_right shortened at the edge of the left nozzle's reach."));
}

TEST_CASE("The brim and skirt reach rules run on every dual-nozzle Bambu preset and nowhere else", "[BrimSkirtReach]")
{
    size_t applies = 0, single = 0;
    for (const Preset &printer : bbl_bundle().printers.get_presets()) {
        if (!printer.is_system || printer.config.opt_string("printer_model").empty())
            continue;
        const std::string  model = printer.config.opt_string("printer_model");
        const bool         dual  = model == "Bambu Lab H2D" || model == "Bambu Lab H2D Pro" || model == "Bambu Lab H2C" || model == "Bambu Lab X2D";
        Print              print;
        Model              one;
        DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        cfg.apply(printer.config, true);
        print.is_BBL_printer() = true;
        add_box(one, "cube", 100., 1., 1);
        print.apply(one, cfg);
        INFO(printer.name);
        CHECK(NozzleReach(print).empty() == !dual);
        (dual ? applies : single) += 1;
    }
    CHECK(applies == 16);
    CHECK(single > 20);
}

TEST_CASE("A line is cut where its edge leaves the area", "[BrimSkirtReach]")
{
    const auto     at    = [](double x, double y) { return Point::new_scale(x, y); };
    const Polygons right = { Polygon{ at(25, 0), at(350, 0), at(350, 320), at(25, 320) } };
    const float    width = float(scale_(0.5));

    SECTION("an open line")
    {
        const Polylines cut = cut_line_to_area(Polyline{ at(10, 10), at(60, 10) }, right, width);
        REQUIRE(cut.size() == 1);
        CHECK_THAT(std::min(unscale<double>(cut.front().first_point().x()), unscale<double>(cut.front().last_point().x())), WithinAbs(25.25, 0.01));
        CHECK_THAT(unscale<double>(cut.front().length()), WithinAbs(34.75, 0.01));
    }
    SECTION("a loop that starts inside stays one line")
    {
        const Polylines cut = cut_line_to_area(Polyline{ at(60, 10), at(60, 50), at(10, 50), at(10, 10), at(60, 10) }, right, width);
        REQUIRE(cut.size() == 1);
        CHECK_THAT(unscale<double>(cut.front().length()), WithinAbs(34.75 + 40. + 34.75, 0.02));
    }
    SECTION("a loop outside is gone")
    {
        CHECK(cut_line_to_area(Polyline{ at(5, 10), at(20, 10), at(20, 50), at(5, 50), at(5, 10) }, right, width).empty());
    }
}

TEST_CASE("A nozzle reaches what lies inside its area and a tenth of a millimetre around it", "[BrimSkirtReach]")
{
    const auto at   = [](double x, double y) { return Point::new_scale(x, y); };
    const auto area = [&at](double from, double to) { return Polygons{ Polygon{ at(from, 0), at(to, 0), at(to, 320), at(from, 320) } }; };
    CHECK(NozzleReach().empty());
    CHECK(NozzleReach().reaches(0, Points{ at(-100, 0) }));
    const NozzleReach reach({ area(0, 325), area(25, 350) });
    CHECK(reach.reaches(0, Points{ at(1, 1), at(325, 100) }));
    CHECK(reach.reaches(0, Points{ at(325.09, 100) }));
    CHECK_FALSE(reach.reaches(0, Points{ at(1, 1), at(325.11, 100) }));
    CHECK(reach.reaches(1, Points{ at(24.91, 100) }));
    CHECK_FALSE(reach.reaches(1, Points{ at(24.89, 100) }));
    CHECK(reach.reaches(-1, Points{ at(24, 100) })); // a nozzle that is not known
    // The outermost line runs half a line inside the edge of the brim.
    const ExPolygons brim{ ExPolygon(Polygon{ at(24.7, 100), at(60, 100), at(60, 150), at(24.7, 150) }) };
    CHECK(reach.reaches_brim(1, brim, float(scale_(0.5))));
    CHECK_FALSE(reach.reaches_brim(1, brim, float(scale_(0.3))));
}
