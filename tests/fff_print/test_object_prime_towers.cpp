#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/ExtruderAreas.hpp"
#include "libslic3r/GCode/ConflictChecker.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ModelArrange.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <functional>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

// Per-object prime towers, PR 3 and PR 4 (tests/design_per_object_prime_towers.md): with prime_tower_per_object on a plate
// printed by object, every copy that changes filament gets its own tower beside it (Type 1 on Bambu Lab printers, Type 2 on
// the U1 and Voron), printed inside its own block. With the setting off nothing changes (the G-code gate proves that).

using namespace Slic3r;

namespace {

PresetBundle &vendor_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    auto it = bundles.find(vendor);
    if (it != bundles.end())
        return *it->second;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("objtowers_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto b = std::make_unique<PresetBundle>();
    b->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                     library.get());
    set_data_dir(saved_data_dir);
    return *(bundles[vendor] = std::move(b));
}

struct Machine
{
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament;
    Vec2d       bed_center;
    // The plate tower's position (the presets' own may not suit these plates); only a one-copy plate builds it.
    Vec2d       tower;
    bool        bbl;
};

const Machine X1C{ "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", { 128., 128. }, { 30., 200. }, true };
const Machine H2D{ "BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", { 165., 160. }, { 40., 250. }, true };
const Machine H2C{ "BBL", "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C", { 165., 160. }, { 40., 250. }, true };
const Machine U1{ "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle", { 135., 135. }, { 30., 210. }, false };
// A Type 2 single-extruder multi-material printer (the gate's Voron case): its tower purges by the flush matrix and, by
// layer, ends with a final purge.
const Machine Voron{ "Voron", "Voron 2.4 300 0.4 nozzle", "0.20mm Standard @Voron", "Generic PLA @System", { 150., 150. }, { 30., 240. }, false };

DynamicPrintConfig machine_config(const Machine &m, bool per_object, bool by_object = true, bool tower = true)
{
    PresetBundle &b = vendor_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = std::vector<std::string>(2, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", tower ? "1" : "0" },
        { "prime_tower_per_object", per_object ? "1" : "0" },
        { "wipe_tower_x", m.tower.x() },
        { "wipe_tower_y", m.tower.y() },
        { "wipe_tower_rotation_angle", 0 },
        { "gcode_comments", 1 },
        { "print_sequence", by_object ? "by object" : "by layer" },
    });
    return cfg;
}

// A 20 x 20 x 1 mm cube: walls in filament 1 and infill in filament `infill` (2: every layer changes filament).
ModelObject *add_cube(Model &model, const std::string &name, int infill, const Vec3f &scale = Vec3f(1.f, 1.f, 0.05f))
{
    TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
    cube.scale(scale);
    ModelObject *object = model.add_object();
    object->name        = name;
    object->add_volume(cube);
    object->volumes.front()->name = name;
    object->config.set("wall_filament", 1);
    object->config.set("sparse_infill_filament", infill);
    object->config.set("solid_infill_filament", infill);
    return object;
}

void place(ModelObject *object, const Vec2d &pos)
{
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(pos.x(), pos.y(), 0.));
    object->center_around_origin();
    object->ensure_on_bed();
}

// Cubes in a row along X, `gap` mm apart (centre to centre), around the bed centre; colours[i] is the infill filament.
void add_row(Model &model, const Machine &m, const std::vector<int> &colours, double gap)
{
    for (size_t i = 0; i < colours.size(); ++i) {
        ModelObject *object = add_cube(model, "cube" + std::to_string(i), colours[i]);
        place(object, Vec2d(m.bed_center.x() + gap * (double(i) - 0.5 * double(colours.size() - 1)), m.bed_center.y()));
    }
}

StringObjectException apply_validate(Print &print, Model &model, const DynamicPrintConfig &cfg, const Machine &m,
                                     std::vector<StringObjectException> *warnings = nullptr)
{
    print.is_BBL_printer() = m.bbl;
    print.apply(model, cfg);
    return print.validate(warnings);
}

void process(Print &print, Model &model, const DynamicPrintConfig &cfg, const Machine &m)
{
    const StringObjectException error = apply_validate(print, model, cfg, m);
    REQUIRE(error.string.empty());
    print.set_status_silent();
    print.process();
}

size_t count_of(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

// The G-code of each copy's block: split where the export moves to the next copy.
std::vector<std::string> blocks_of(const std::string &gcode)
{
    const std::string        marker = "move to origin position for next object";
    std::vector<std::string> out;
    size_t                   start = 0;
    for (size_t pos = gcode.find(marker); pos != std::string::npos; pos = gcode.find(marker, pos + marker.size())) {
        out.push_back(gcode.substr(start, pos - start));
        start = pos;
    }
    out.push_back(gcode.substr(start));
    return out;
}

const std::string TOWER_START = "WIPE_TOWER_START";

// The extruding moves inside a block's tower sections (between WIPE_TOWER_START and WIPE_TOWER_END): where they lie on the
// bed, and the highest Z they print at.
struct TowerMoves
{
    BoundingBoxf box;
    double       max_z      = 0.;
    // The lowest Z any move of the block goes to (towers or not).
    double       min_any_z  = std::numeric_limits<double>::max();
    size_t       extrusions = 0;
};

TowerMoves tower_moves(const std::string &block)
{
    TowerMoves         out;
    bool               in_tower = false;
    double             z        = 0.;
    std::istringstream lines(block);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("WIPE_TOWER_START") != std::string::npos) {
            in_tower = true;
            continue;
        }
        if (line.find("WIPE_TOWER_END") != std::string::npos) {
            in_tower = false;
            continue;
        }
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        if (const size_t comment = line.find(';'); comment != std::string::npos)
            line.resize(comment);
        std::istringstream words(line);
        bool               has_x = false, has_y = false;
        double             x = 0., y = 0., e = 0.;
        for (std::string word; words >> word;) {
            if (word.size() < 2)
                continue;
            const double value = std::atof(word.c_str() + 1);
            switch (word.front()) {
            case 'X': x = value; has_x = true; break;
            case 'Y': y = value; has_y = true; break;
            case 'Z': z = value; out.min_any_z = std::min(out.min_any_z, z); break;
            case 'E': e = value; break;
            default: break;
            }
        }
        if (in_tower && has_x && has_y && e > 0.) {
            out.box.merge(Vec2d(x, y));
            out.max_z = std::max(out.max_z, z);
            ++out.extrusions;
        }
    }
    return out;
}

// Where a block prints its outer walls, and how much filament they take (the relative E of the moves).
struct WallMoves
{
    BoundingBoxf box;
    double       e = 0.;
};

WallMoves outer_wall_moves(const std::string &block)
{
    WallMoves          out;
    bool               in_wall = false;
    std::istringstream lines(block);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(";TYPE:", 0) == 0 || line.rfind("; FEATURE:", 0) == 0) {
            in_wall = line.find("Outer wall") != std::string::npos;
            continue;
        }
        if (!in_wall || line.rfind("G1 ", 0) != 0)
            continue;
        if (const size_t comment = line.find(';'); comment != std::string::npos)
            line.resize(comment);
        std::istringstream words(line);
        bool               has_x = false, has_y = false;
        double             x = 0., y = 0., e = 0.;
        for (std::string word; words >> word;) {
            const double value = std::atof(word.c_str() + 1);
            switch (word.front()) {
            case 'X': x = value; has_x = true; break;
            case 'Y': y = value; has_y = true; break;
            case 'E': e = value; break;
            default: break;
            }
        }
        if (has_x && has_y && e > 0.) {
            out.box.merge(Vec2d(x, y));
            out.e += e;
        }
    }
    return out;
}

// G-code per block on a Type 2 printer: each block prints its own tower, where that tower stands, no higher than its copy;
// no print-start priming, no final purge.
void check_type2_blocks(Print &print)
{
    REQUIRE(print.object_wipe_towers().size() == 2);
    std::string gcode;
    REQUIRE_NOTHROW(gcode = Test::gcode(print));
    CHECK(print.by_object_plan_misses() == 0);
    CHECK(count_of(gcode, "CP PRIMING") == 0);
    CHECK(count_of(gcode, "M1 Remove priming towers") == 0);
    const std::vector<std::string> blocks = blocks_of(gcode);
    REQUIRE(blocks.size() == 2);
    for (size_t i = 0; i < blocks.size(); ++i) {
        INFO("block " << i);
        const ObjectWipeTower &tower = *print.object_wipe_towers()[i];
        CHECK(count_of(blocks[i], TOWER_START) > 0);
        CHECK(count_of(blocks[i], TOWER_START) == count_of(blocks[i], "WIPE_TOWER_END"));
        const TowerMoves moves = tower_moves(blocks[i]);
        REQUIRE(moves.extrusions > 0);
        // Where the plan put this copy's tower (its generated outline, brim included; rotation 0), not where the other
        // copy's tower or the plate tower's wipe_tower_x / wipe_tower_y would be.
        REQUIRE(tower.data->wipe_tower_mesh_data.has_value());
        BoundingBox outline = get_extents(tower.data->wipe_tower_mesh_data->bottom);
        BoundingBoxf expected(unscale(outline.min) + tower.pos, unscale(outline.max) + tower.pos);
        expected.offset(3.);
        INFO("tower moves " << moves.box.min.transpose() << " - " << moves.box.max.transpose() << ", expected " << expected.min.transpose()
                            << " - " << expected.max.transpose());
        CHECK(expected.contains(moves.box.min));
        CHECK(expected.contains(moves.box.max));
        // Never below the bed. The first tower change of a later block once 'unlifted' the z-hop the travel to the copy
        // had taken, below the first layer (U1: G1 Z-.15).
        CHECK(moves.min_any_z >= print.config().z_offset.value - 1e-6);
        // Never taller than its own copy (1 mm cubes).
        const double top = unscale<double>(tower.instance->print_object->size().z());
        CHECK(moves.max_z <= top + print.config().z_offset.value + 0.25);
        // No final purge at the end of the block.
        CHECK(tower.data->final_purge->gcode.empty());
    }
    // The summed statistics are the towers' own.
    std::vector<float> sum(print.config().filament_diameter.size(), 0.f);
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers())
        for (size_t i = 0; i < tower->data->used_filament.size() && i < sum.size(); ++i)
            sum[i] += tower->data->used_filament[i];
    REQUIRE(print.object_tower_statistics().used_filament.size() == sum.size());
    for (size_t i = 0; i < sum.size(); ++i)
        CHECK(std::abs(print.object_tower_statistics().used_filament[i] - sum[i]) < 1e-4f);
    CHECK(sum[0] + sum[1] > 0.f);
}

} // namespace

TEST_CASE("Object towers: normalize_fdm_2 keeps the tower only for an opted-in by-object plate of copies", "[ObjectTowers]")
{
    auto make = [](bool per_object, const char *sequence, const char *printer_model, bool spiral) {
        DynamicPrintConfig cfg;
        cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
        cfg.set_key_value("prime_tower_per_object", new ConfigOptionBool(per_object));
        cfg.set_deserialize_strict({ { "print_sequence", sequence } });
        cfg.set_key_value("printer_model", new ConfigOptionString(printer_model));
        cfg.set_key_value("spiral_mode", new ConfigOptionBool(spiral));
        return cfg;
    };
    struct Row { bool per_object; const char *sequence; const char *model; bool spiral; int copies; int filaments; bool tower; };
    const Row rows[] = {
        { false, "by object", "Bambu Lab X1 Carbon", false, 2, 2, false }, // today: off for several copies
        { true,  "by object", "Bambu Lab X1 Carbon", false, 2, 2, true },  // opted in: kept
        { true,  "by object", "Bambu Lab X1 Carbon", false, 1, 2, true },  // one copy: kept, as today
        { false, "by object", "Bambu Lab X1 Carbon", false, 1, 2, true },
        { true,  "by object", "Bambu Lab X1 Carbon", false, 2, 1, false }, // one filament: off, as today
        { true,  "by object", "Bambu Lab X1 Carbon", true,  2, 2, false }, // spiral vase
        { true,  "by object", "Snapmaker U1",        false, 2, 2, true },  // Type 2 (PR 4): kept
        { false, "by object", "Snapmaker U1",        false, 2, 2, false }, // Type 2, off: as today
        { true,  "by object", "Voron 2.4 300",       false, 2, 2, true },  // Type 2, SEMM
        { true,  "by layer",  "Bambu Lab X1 Carbon", false, 2, 2, true },  // by layer: untouched
    };
    for (const Row &row : rows) {
        DynamicPrintConfig cfg = make(row.per_object, row.sequence, row.model, row.spiral);
        cfg.normalize_fdm_2(row.copies, row.filaments);
        INFO(row.model << " per_object=" << row.per_object << " " << row.sequence << " spiral=" << row.spiral << " copies=" << row.copies
                       << " filaments=" << row.filaments);
        CHECK(cfg.opt_bool("enable_prime_tower") == row.tower);
    }
}

TEST_CASE("Object towers: predicates, off and on (X1C, two 2-colour cubes by object)", "[ObjectTowers]")
{
    SECTION("off: no plate tower, no object towers, as today")
    {
        Print print;
        Model model;
        add_row(model, X1C, { 2, 2 }, 110.);
        process(print, model, machine_config(X1C, false), X1C);
        CHECK_FALSE(print.config().enable_prime_tower.value);
        CHECK_FALSE(print.object_towers_requested());
        CHECK_FALSE(print.has_wipe_tower());
        CHECK_FALSE(print.has_object_wipe_towers());
    }
    SECTION("on: the tower stays on in the config, the plate has no plate tower, each copy has its own")
    {
        Print print;
        Model model;
        add_row(model, X1C, { 2, 2 }, 110.);
        process(print, model, machine_config(X1C, true), X1C);
        CHECK(print.config().enable_prime_tower.value);
        CHECK(print.object_towers_requested());
        CHECK(print.object_tower_mode());
        CHECK_FALSE(print.has_wipe_tower());
        REQUIRE(print.object_wipe_towers().size() == 2);
        CHECK(print.object_wipe_towers()[0]->instance != print.object_wipe_towers()[1]->instance);
        CHECK(print.wipe_tower_data().tool_changes.empty());
    }
    SECTION("on, one copy: the by-layer plate tower of today")
    {
        Print print;
        Model model;
        add_row(model, X1C, { 2 }, 110.);
        process(print, model, machine_config(X1C, true), X1C);
        CHECK_FALSE(print.object_towers_requested());
        CHECK(print.has_wipe_tower());
        CHECK_FALSE(print.has_object_wipe_towers());
    }
}

TEST_CASE("Object towers: a Type 2 printer builds its towers too, with no notice (U1)", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, U1, { 2, 2 }, 110.);
    std::vector<StringObjectException> warnings;
    const StringObjectException error = apply_validate(print, model, machine_config(U1, true), U1, &warnings);
    REQUIRE(error.string.empty());
    CHECK(print.wipe_tower_type() == WipeTowerType::Type2);
    CHECK(print.config().enable_prime_tower.value);
    CHECK(print.object_towers_requested());
    CHECK(print.object_tower_mode());
    CHECK_FALSE(print.has_wipe_tower());
    for (const StringObjectException &w : warnings) {
        INFO(w.string);
        CHECK(w.opt_key != "prime_tower_per_object");
    }
    print.set_status_silent();
    print.process();
    REQUIRE(print.object_wipe_towers().size() == 2);
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers()) {
        // No print-start priming and no final purge on a copy's tower.
        REQUIRE(tower->data->priming != nullptr);
        CHECK(tower->data->priming->empty());
        REQUIRE(tower->data->final_purge != nullptr);
        CHECK(tower->data->final_purge->gcode.empty());
        CHECK_FALSE(tower->data->tool_changes.empty());
        REQUIRE(tower->data->wipe_tower_mesh_data.has_value());
        CHECK_FALSE(tower->data->wipe_tower_mesh_data->bottom.empty());
    }
    // The plate tower is not generated.
    CHECK(print.wipe_tower_data().tool_changes.empty());
}

TEST_CASE("Object towers: each tower stands beside its copy, on the bed, clear of the other copy", "[ObjectTowers]")
{
    for (const Machine *m : { &X1C, &H2D, &U1 }) {
        DYNAMIC_SECTION(m->printer)
        {
            Print print;
            Model model;
            add_row(model, *m, { 2, 2 }, 110.);
            process(print, model, machine_config(*m, true), *m);
            const ObjectTowerPlan plan = print.plan_object_towers();
            REQUIRE(plan.towers.size() == 2);
            CHECK(plan.warnings.empty());
            Polygon bed;
            bed.points = get_bed_shape(print.config());
            for (const ObjectTowerPlacement &t : plan.towers) {
                REQUIRE(t.placed);
                CHECK(diff(Polygons{ t.outline }, Polygons{ bed }).empty());
                for (const PrintObject *object : print.objects())
                    for (const PrintInstance &instance : object->instances()) {
                        Polygon hull = object->model_object()->convex_hull_2d(Geometry::assemble_transform(
                            Vec3d::Zero(), instance.model_instance->get_rotation(), instance.model_instance->get_scaling_factor(),
                            instance.model_instance->get_mirror()));
                        hull.translate(instance.shift - object->center_offset());
                        // Never on a copy, its own included.
                        CHECK(intersection(Polygons{ hull }, Polygons{ t.outline }).empty());
                    }
            }
            // The generated towers are where the plan put them.
            for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers()) {
                const ObjectTowerPlacement *t = plan.find(tower->instance);
                REQUIRE(t != nullptr);
                CHECK(tower->pos == t->pos);
            }
        }
    }
}

TEST_CASE("Object towers: a copy that has no room keeps printing, without a tower and with a notice", "[ObjectTowers]")
{
    // Two 120 x 238 mm slabs 10 mm apart fill the X1C's bed (its cutter exclusion cleared): no side of either has room
    // for a tower.
    Print print;
    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = add_cube(model, "slab" + std::to_string(i), 2, Vec3f(6.f, 11.9f, 0.05f));
        place(object, Vec2d(63. + 130. * i, 128.));
    }
    DynamicPrintConfig cfg = machine_config(X1C, true);
    cfg.option<ConfigOptionPoints>("bed_exclude_area", true)->values.clear();
    std::vector<StringObjectException> warnings;
    const StringObjectException error = apply_validate(print, model, cfg, X1C, &warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());
    const ObjectTowerPlan plan = print.plan_object_towers();
    REQUIRE(plan.towers.size() == 2);
    CHECK_FALSE(plan.towers[0].placed);
    CHECK_FALSE(plan.towers[1].placed);
    CHECK(plan.warnings.size() == 2);
    size_t noticed = 0;
    for (const StringObjectException &w : warnings)
        noticed += w.opt_key == "prime_tower_per_object" ? 1 : 0;
    CHECK(noticed == 2);
    print.set_status_silent();
    print.process();
    CHECK_FALSE(print.has_object_wipe_towers());
    CHECK_FALSE(print.has_wipe_tower());
}

// Five 2-colour cubes on the H2D: three in a row at the front, two behind (the cap is 4 since 2026-11-27, owner).
static void add_five(Model &model)
{
    const Vec2d spots[] = { { 70., 100. }, { 165., 100. }, { 260., 100. }, { 117., 220. }, { 212., 220. } };
    for (size_t i = 0; i < 5; ++i)
        place(add_cube(model, "cube" + std::to_string(i), 2), spots[i]);
}

TEST_CASE("Object towers: at most four towers per plate, in model list order", "[ObjectTowers]")
{
    STATIC_REQUIRE(ObjectTowerPlan::max_object_towers == 4);
    Print print;
    Model model;
    add_five(model);
    process(print, model, machine_config(H2D, true), H2D);
    const ObjectTowerPlan plan = print.plan_object_towers();
    REQUIRE(plan.towers.size() == 4);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(plan.towers[i].instance->model_instance->get_object()->name == "cube" + std::to_string(i));
        CHECK(plan.towers[i].placed);
    }
    // The fifth prints without a tower, with the notice.
    REQUIRE(plan.warnings.size() == 1);
    CHECK(plan.warnings.front().find("cube4") != std::string::npos);
    CHECK(plan.warnings.front().find("at most 4 prime towers") != std::string::npos);
    CHECK(print.object_wipe_towers().size() == 4);
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers())
        CHECK(tower->instance->model_instance->get_object()->name != "cube4");
}

TEST_CASE("Object towers: three and four towers on one plate", "[ObjectTowers]")
{
    for (const Machine *m : { &X1C, &H2D }) {
        for (size_t count : { size_t(3), size_t(4) }) {
            DYNAMIC_SECTION(m->printer << ", " << count << " copies")
            {
                Print print;
                Model model;
                // Two rows of short 2-colour cubes, 100 mm apart in both directions.
                for (size_t i = 0; i < count; ++i)
                    place(add_cube(model, "cube" + std::to_string(i), 2),
                          Vec2d(m->bed_center.x() - 50. + 100. * double(i % 2), m->bed_center.y() - 50. + 100. * double(i / 2)));
                process(print, model, machine_config(*m, true), *m);
                const ObjectTowerPlan plan = print.plan_object_towers();
                REQUIRE(plan.towers.size() == count);
                CHECK(plan.warnings.empty());
                for (const ObjectTowerPlacement &t : plan.towers)
                    CHECK(t.placed);
                CHECK(print.object_wipe_towers().size() == count);
            }
        }
    }
}

TEST_CASE("Object towers: a single-colour copy gets no tower and prints its block as without the setting", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 1 }, 110.);
    process(print, model, machine_config(X1C, true), X1C);
    const ObjectTowerPlan plan = print.plan_object_towers();
    REQUIRE(plan.towers.size() == 1);
    CHECK(plan.towers.front().instance->model_instance->get_object()->name == "cube0");
    REQUIRE(print.object_wipe_towers().size() == 1);
    const std::string              gcode  = Test::gcode(print);
    const std::vector<std::string> blocks = blocks_of(gcode);
    REQUIRE(blocks.size() == 2);
    // The towered block has its tower; the single-colour one has none.
    size_t with_tower = 0;
    for (const std::string &block : blocks)
        with_tower += count_of(block, TOWER_START) > 0 ? 1 : 0;
    CHECK(with_tower == 1);
}

TEST_CASE("Object towers: G-code per block (X1C, two 2-colour cubes)", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    process(print, model, machine_config(X1C, true), X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    const std::string              gcode  = Test::gcode(print);
    const std::vector<std::string> blocks = blocks_of(gcode);
    REQUIRE(blocks.size() == 2);
    for (size_t i = 0; i < blocks.size(); ++i) {
        INFO("block " << i);
        // Each block prints its own tower: one tower section per tower layer of its own tower.
        const ObjectWipeTower *tower = print.object_wipe_towers()[i].get();
        size_t                 planned = 0;
        for (const std::vector<WipeTower::ToolChangeResult> &layer : tower->data->tool_changes)
            planned += layer.size();
        CHECK(planned > 0);
        CHECK(count_of(blocks[i], TOWER_START) > 0);
        // Every tower section that starts in the block ends in it.
        CHECK(count_of(blocks[i], TOWER_START) == count_of(blocks[i], "WIPE_TOWER_END"));
    }
    // The summed statistics are the towers' own.
    std::vector<float> sum(print.config().filament_diameter.size(), 0.f);
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers())
        for (size_t i = 0; i < tower->data->used_filament.size() && i < sum.size(); ++i)
            sum[i] += tower->data->used_filament[i];
    REQUIRE(print.object_tower_statistics().used_filament.size() == sum.size());
    for (size_t i = 0; i < sum.size(); ++i)
        CHECK(std::abs(print.object_tower_statistics().used_filament[i] - sum[i]) < 1e-4f);
    CHECK(print.object_tower_statistics().used_filament[0] + print.object_tower_statistics().used_filament[1] > 0.f);
    // A copy's tower has no final purge.
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers()) {
        REQUIRE(tower->data->final_purge != nullptr);
        CHECK(tower->data->final_purge->gcode.empty());
    }
}

TEST_CASE("Object towers: two copies of one object get a tower each", "[ObjectTowers]")
{
    Print print;
    Model model;
    ModelObject *object = add_cube(model, "twin", 2);
    place(object, Vec2d(X1C.bed_center.x() - 55., X1C.bed_center.y()));
    object->add_instance()->set_offset(Vec3d(X1C.bed_center.x() + 55., X1C.bed_center.y(), object->instances.front()->get_offset().z()));
    process(print, model, machine_config(X1C, true), X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    CHECK(print.object_wipe_towers()[0]->pos != print.object_wipe_towers()[1]->pos);
    const std::string gcode = Test::gcode(print);
    for (const std::string &block : blocks_of(gcode))
        CHECK(count_of(block, TOWER_START) > 0);
}

// Every copy printed in every copy's turn: the tower next to a block re-sorted the block's instances by all copies.
TEST_CASE("Object towers: a block prints its own copy and no other (copies of one object)", "[ObjectTowers]")
{
    const Machine *machine = GENERATE(&U1, &X1C, &Voron);
    const int      copies  = GENERATE(2, 1);
    INFO(machine->printer << ", " << copies << " copies");
    const double first_x = machine->bed_center.x() - (copies == 1 ? 0. : 55.);
    // The walls' filament per block, without towers and with one per copy.
    std::vector<double> plain;
    for (const bool per_object : { false, true }) {
        INFO("prime tower per object " << per_object);
        Print        print;
        Model        model;
        ModelObject *object = add_cube(model, "twin", 2);
        place(object, Vec2d(first_x, machine->bed_center.y()));
        if (copies == 2)
            object->add_instance()->set_offset(Vec3d(first_x + 110., machine->bed_center.y(), object->instances.front()->get_offset().z()));
        process(print, model, machine_config(*machine, per_object, true, per_object), *machine);
        REQUIRE(print.objects().size() == 1);
        // One copy has the plate tower, several have one each.
        CHECK(print.has_wipe_tower() == (per_object && copies == 1));
        CHECK(print.object_wipe_towers().size() == (per_object && copies == 2 ? 2 : 0));
        const std::vector<std::string> blocks = blocks_of(Test::gcode(print));
        REQUIRE(blocks.size() == size_t(copies));
        for (size_t i = 0; i < blocks.size(); ++i) {
            INFO("block " << i);
            const WallMoves walls = outer_wall_moves(blocks[i]);
            REQUIRE(walls.e > 0.);
            const Vec2d at(first_x + 110. * double(i), machine->bed_center.y());
            INFO("walls " << walls.box.min.transpose() << " - " << walls.box.max.transpose() << ", copy at " << at.transpose());
            // 20 mm cubes, 110 mm apart; the X1C's nozzle offset moves its walls by 2 mm.
            CHECK(BoundingBoxf(at - Vec2d(14., 14.), at + Vec2d(14., 14.)).contains(walls.box));
            if (!per_object)
                plain.push_back(walls.e);
            else
                CHECK(walls.e == Approx(plain[i]).epsilon(0.01));
        }
    }
}

TEST_CASE("Object towers: a tower follows its copy when the copy moves", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    const DynamicPrintConfig cfg = machine_config(X1C, true);
    process(print, model, cfg, X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    const Vec2d before = print.object_wipe_towers()[0]->pos;
    // Move every copy 10 mm back: the towers move with them.
    for (ModelObject *object : model.objects)
        for (ModelInstance *instance : object->instances)
            instance->set_offset(instance->get_offset() + Vec3d(0., 10., 0.));
    process(print, model, cfg, X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    const Vec2d after = print.object_wipe_towers()[0]->pos;
    CHECK(std::abs(after.y() - before.y() - 10.) < 1e-6);
}

TEST_CASE("Object towers: a copy's tower on a raft keeps its gap layer and re-runs cleanly", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    DynamicPrintConfig cfg = machine_config(X1C, true);
    cfg.set_deserialize_strict({ { "raft_layers", 3 }, { "raft_contact_distance", 0.6 } });
    process(print, model, cfg, X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    std::vector<size_t> support_layers;
    for (const PrintObject *object : print.objects())
        support_layers.push_back(object->support_layers().size());
    const size_t virtual_layers = print.object_wipe_towers()[0]->data->virtual_support_layers.size();
    // Re-run only the tower step (a flush volume change does that): nothing is added to the objects, the copy's tower has
    // the same tower-only layers.
    DynamicPrintConfig cfg2 = cfg;
    cfg2.set_deserialize_strict({ { "flush_multiplier", 0.9 } });
    process(print, model, cfg2, X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    for (size_t i = 0; i < print.objects().size(); ++i)
        CHECK(print.objects()[i]->support_layers().size() == support_layers[i]);
    CHECK(print.object_wipe_towers()[0]->data->virtual_support_layers.size() == virtual_layers);
}

TEST_CASE("Object towers: H2C blocks print M620.14 beside their own tower", "[ObjectTowers][slow]")
{
    Print print;
    Model model;
    add_row(model, H2C, { 2, 2 }, 120.);
    DynamicPrintConfig cfg = machine_config(H2C, true);
    cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" } });
    process(print, model, cfg, H2C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    const std::string              gcode  = Test::gcode(print);
    const std::vector<std::string> blocks = blocks_of(gcode);
    REQUIRE(blocks.size() == 2);
    for (const std::string &block : blocks) {
        CHECK(count_of(block, TOWER_START) > 0);
        CHECK(count_of(block, "M620.14") > 0);
    }
}

// Owner hand test of #1207 (objtowers3_error.3mf): each object is two touching cubes, one part in filament 2 and one in
// filament 1, so the copy's first layer starts on one filament and its last layer ends on the other. The export chained even
// the first block from ToolOrdering(object, -1)'s last filament, so that block's ordering started with another filament than
// the start G-code loaded, and it makes no tool change before the block. GCode::process_layer starts the layer with the
// loaded filament; the copy's tower planned from its ordering's first one, so the first change went the other way:
// "append_tcr unexpected toolchange: layer_idx=0 ... requested=1 expected=0 initial=1". The first block now keeps the
// ordering the start G-code was written for.
TEST_CASE("Object towers: a copy that ends on another filament than it starts with (owner's two-part objects)", "[ObjectTowers]")
{
    // Type 1 (X1C) and Type 2 (U1): both towers start their first change from the filament loaded when the block starts.
    for (const Machine *m : { &X1C, &U1 }) {
        DYNAMIC_SECTION(m->printer)
        {
            Print print;
            Model model;
            for (int i = 0; i < 2; ++i) {
                ModelObject *object = model.add_object();
                object->name        = "assembly" + std::to_string(i);
                for (int part = 0; part < 2; ++part) {
                    TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
                    cube.scale(Vec3f(1.f, 1.f, 0.05f)); // 20 x 20 x 1 mm: 5 layers at 0.2 mm
                    cube.translate(part == 0 ? 0.5f : -20.5f, 0.f, 0.f); // 1 mm apart, as the owner's cubes
                    ModelVolume *volume = object->add_volume(cube);
                    volume->name        = "cube" + std::to_string(part);
                    volume->config.set("extruder", part == 0 ? 2 : 1);
                }
                object->config.set("extruder", 2);
                place(object, Vec2d(m->bed_center.x() + (i == 0 ? -65. : 65.), m->bed_center.y()));
            }
            process(print, model, machine_config(*m, true), *m);

            const ByObjectPlan &plan = print.by_object_plan();
            REQUIRE(plan.blocks.size() == 2);
            // The case this covers: the first copy ends on another filament than the start G-code loads.
            const ToolOrdering fresh(*plan.blocks[0].instance->print_object, (unsigned int) -1);
            REQUIRE(fresh.first_extruder() != fresh.last_extruder());
            CHECK(plan.blocks[0].loaded_extruder == fresh.first_extruder());
            CHECK(plan.blocks[0].first_extruder == plan.blocks[0].loaded_extruder);
            // Later blocks start after their entry change.
            CHECK(plan.blocks[1].loaded_extruder == plan.blocks[1].first_extruder);
            REQUIRE(print.object_wipe_towers().size() == 2);
            // Each tower's first change starts from the filament loaded when its block starts.
            for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers()) {
                const ByObjectBlock *block = nullptr;
                for (const ByObjectBlock &b : plan.blocks)
                    if (b.instance == tower->instance)
                        block = &b;
                REQUIRE(block != nullptr);
                const WipeTower::ToolChangeResult *first_change = nullptr;
                for (const std::vector<WipeTower::ToolChangeResult> &layer : tower->data->tool_changes) {
                    for (const WipeTower::ToolChangeResult &tcr : layer)
                        if (tcr.initial_tool != tcr.new_tool) {
                            first_change = &tcr;
                            break;
                        }
                    if (first_change != nullptr)
                        break;
                }
                REQUIRE(first_change != nullptr);
                CHECK(first_change->initial_tool == int(block->loaded_extruder));
            }

            std::string gcode;
            REQUIRE_NOTHROW(gcode = Test::gcode(print));
            CHECK(print.by_object_plan_misses() == 0);
            // The travel to the second copy may be split into several moves (each carries the comment blocks_of() splits on).
            const std::vector<std::string> blocks = blocks_of(gcode);
            REQUIRE(blocks.size() >= 2);
            CHECK(count_of(blocks.front(), TOWER_START) > 0);
            CHECK(count_of(blocks.back(), TOWER_START) > 0);
        }
    }
}

TEST_CASE("Object towers: G-code per block on the U1 (G12, two 2-colour cubes)", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, U1, { 2, 2 }, 110.);
    process(print, model, machine_config(U1, true), U1);
    check_type2_blocks(print);
}

TEST_CASE("Object towers: a single-extruder multi-material Type 2 printer (Voron) has no final purge per block", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, Voron, { 2, 2 }, 110.);
    const DynamicPrintConfig cfg = machine_config(Voron, true);
    REQUIRE(cfg.opt_bool("single_extruder_multi_material"));
    process(print, model, cfg, Voron);
    CHECK(print.wipe_tower_type() == WipeTowerType::Type2);
    REQUIRE(print.object_tower_mode());
    check_type2_blocks(print);
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers()) {
        CHECK(tower->data->priming->empty());
        CHECK_FALSE(tower->data->final_purge_drop);
    }
}

TEST_CASE("Object towers: setting off on the U1 builds no towers, as today", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, U1, { 2, 2 }, 110.);
    process(print, model, machine_config(U1, false), U1);
    CHECK_FALSE(print.config().enable_prime_tower.value);
    CHECK_FALSE(print.object_towers_requested());
    CHECK_FALSE(print.has_wipe_tower());
    CHECK_FALSE(print.has_object_wipe_towers());
    const std::string gcode = Test::gcode(print);
    CHECK(count_of(gcode, TOWER_START) == 0);
}

// ---------------------------------------------------------------------------------------------
// PR 5 (GUI): the dragged position (prime_tower_offset_x/y) and the per-object opt-out (object_prime_tower), both
// object settings.
// ---------------------------------------------------------------------------------------------

namespace {

void set_tower_offset(ModelObject &object, const Vec2d &offset)
{
    object.config.set_key_value("prime_tower_offset_x", new ConfigOptionFloat(offset.x()));
    object.config.set_key_value("prime_tower_offset_y", new ConfigOptionFloat(offset.y()));
}

} // namespace

TEST_CASE("Object towers: the dragged offset and the opt-out round-trip through 3MF as object settings", "[ObjectTowers]")
{
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    set_tower_offset(*model.objects[0], Vec2d(-12.5, 21.25));
    model.objects[1]->config.set_key_value("object_prime_tower", new ConfigOptionBool(false));

    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    const boost::filesystem::path tmp_root = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("objtowers5_%%%%-%%%%");
    boost::filesystem::create_directories(tmp_root);
    const std::string saved_temporary_dir = Slic3r::temporary_dir();
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string file = (tmp_root / "object_towers.3mf").string();

    StoreParams store;
    store.path     = file.c_str();
    store.model    = &model;
    store.config   = &store_config;
    store.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    REQUIRE(store_bbs_3mf(store));

    Model                     loaded;
    DynamicPrintConfig        loaded_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool ok = load_bbs_3mf(file.c_str(), &loaded_config, &ctxt, &loaded, &plate_data, &project_presets, &is_bbl_3mf, &file_version, nullptr,
                                 LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    Slic3r::set_temporary_dir(saved_temporary_dir);
    boost::filesystem::remove_all(tmp_root);
    REQUIRE(ok);
    REQUIRE(loaded.objects.size() == 2);

    const ModelConfigObject &first = loaded.objects[0]->config;
    REQUIRE(first.has("prime_tower_offset_x"));
    REQUIRE(first.has("prime_tower_offset_y"));
    CHECK(std::abs(first.opt_float("prime_tower_offset_x") - -12.5) < 1e-9);
    CHECK(std::abs(first.opt_float("prime_tower_offset_y") - 21.25) < 1e-9);
    CHECK_FALSE(first.has("object_prime_tower"));
    const ModelConfigObject &second = loaded.objects[1]->config;
    REQUIRE(second.has("object_prime_tower"));
    CHECK_FALSE(second.option("object_prime_tower")->getBool());
    CHECK_FALSE(second.has("prime_tower_offset_x"));
}

TEST_CASE("Object towers: a dragged offset re-plans the towers and the G-code, nothing sliced", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    const DynamicPrintConfig cfg = machine_config(X1C, true);
    process(print, model, cfg, X1C);
    REQUIRE(print.object_wipe_towers().size() == 2);
    REQUIRE_FALSE(Test::gcode(print).empty());
    REQUIRE(print.is_step_done(psGCodeExport));

    const ObjectTowerPlan before = print.plan_object_towers();
    REQUIRE(before.towers.size() == 2);
    const ObjectTowerPlacement &auto0 = before.towers[0];
    REQUIRE(auto0.placed);
    // Keep the automatic spot, 3 mm further along: still clear.
    set_tower_offset(*model.objects[0], auto0.pos - auto0.copy_center + Vec2d(0., 3.));
    print.is_BBL_printer() = X1C.bbl;
    CHECK(print.apply(model, cfg) == Print::APPLY_STATUS_INVALIDATED);

    // Nothing sliced re-runs ...
    for (const PrintObject *object : print.objects()) {
        CHECK(object->is_step_done(posSlice));
        CHECK(object->is_step_done(posPerimeters));
        CHECK(object->is_step_done(posPrepareInfill));
        CHECK(object->is_step_done(posInfill));
    }
    // ... the towers and the G-code do (and the skirt and brims, which are laid around the towers).
    CHECK_FALSE(print.is_step_done(psWipeTower));
    CHECK_FALSE(print.is_step_done(psGCodeExport));

    print.set_status_silent();
    print.process();
    const ObjectTowerPlan after = print.plan_object_towers();
    REQUIRE(after.towers.size() == 2);
    CHECK(after.towers[0].from_offset);
    CHECK_FALSE(after.towers[0].offset_rejected);
    CHECK((after.towers[0].pos - (auto0.pos + Vec2d(0., 3.))).norm() < 1e-4);
    const ObjectWipeTower *tower = print.object_wipe_tower(after.towers[0].instance);
    REQUIRE(tower != nullptr);
    CHECK((tower->pos - after.towers[0].pos).norm() < 1e-9);
    // The other copy keeps its automatic tower.
    CHECK_FALSE(after.towers[1].from_offset);
}

TEST_CASE("Object towers: a dragged tower follows its copy after a move", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    const DynamicPrintConfig cfg = machine_config(X1C, true);
    process(print, model, cfg, X1C);
    const ObjectTowerPlan first = print.plan_object_towers();
    REQUIRE(first.towers.size() == 2);
    REQUIRE(first.towers[0].placed);
    const Vec2d offset = first.towers[0].pos - first.towers[0].copy_center + Vec2d(0., 3.);
    set_tower_offset(*model.objects[0], offset);
    process(print, model, cfg, X1C);
    const ObjectTowerPlan dragged = print.plan_object_towers();
    REQUIRE(dragged.towers.size() == 2);
    REQUIRE(dragged.towers[0].from_offset);

    // Move the copy 10 mm back and 5 mm right: its tower keeps its place beside it.
    model.objects[0]->instances[0]->set_offset(model.objects[0]->instances[0]->get_offset() + Vec3d(5., 10., 0.));
    process(print, model, cfg, X1C);
    const ObjectTowerPlan moved = print.plan_object_towers();
    REQUIRE(moved.towers.size() == 2);
    CHECK(moved.towers[0].from_offset);
    CHECK((moved.towers[0].pos - (dragged.towers[0].pos + Vec2d(5., 10.))).norm() < 1e-4);
    CHECK((moved.towers[0].pos - moved.towers[0].copy_center - offset).norm() < 1e-4);
    REQUIRE(print.object_wipe_towers().size() == 2);
    const ObjectWipeTower *tower = print.object_wipe_tower(moved.towers[0].instance);
    REQUIRE(tower != nullptr);
    CHECK((tower->pos - moved.towers[0].pos).norm() < 1e-9);
}

TEST_CASE("Object towers: a tower dragged onto its copy is placed automatically, with a notice", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_row(model, X1C, { 2, 2 }, 110.);
    // The corner 5 mm inside the copy from its centre: on the copy itself.
    set_tower_offset(*model.objects[0], Vec2d(-5., -5.));
    std::vector<StringObjectException> warnings;
    const StringObjectException error = apply_validate(print, model, machine_config(X1C, true), X1C, &warnings);
    REQUIRE(error.string.empty());
    const ObjectTowerPlan plan = print.plan_object_towers();
    REQUIRE(plan.towers.size() == 2);
    CHECK(plan.towers[0].offset_rejected);
    CHECK_FALSE(plan.towers[0].from_offset);
    CHECK(plan.towers[0].placed);
    CHECK((plan.towers[0].requested_pos - (plan.towers[0].copy_center + Vec2d(-5., -5.))).norm() < 1e-4);
    REQUIRE(plan.warnings.size() == 1);
    CHECK(plan.warnings.front().find("cube0") != std::string::npos);
    size_t noticed = 0;
    for (const StringObjectException &w : warnings)
        noticed += w.opt_key == "prime_tower_per_object" ? 1 : 0;
    CHECK(noticed == 1);
    print.set_status_silent();
    print.process();
    CHECK(print.object_wipe_towers().size() == 2);
}

TEST_CASE("Object towers: an object taken out (object_prime_tower off) gets none and leaves the cap to others", "[ObjectTowers]")
{
    Print print;
    Model model;
    add_five(model);
    model.objects[0]->config.set_key_value("object_prime_tower", new ConfigOptionBool(false));
    process(print, model, machine_config(H2D, true), H2D);
    const ObjectTowerPlan plan = print.plan_object_towers();
    REQUIRE(plan.towers.size() == 4);
    // No copy is over the cap (cube0 does not count).
    for (const std::string &w : plan.warnings)
        CHECK(w.find("at most") == std::string::npos);
    for (size_t i = 0; i < 4; ++i)
        CHECK(plan.towers[i].instance->model_instance->get_object()->name == "cube" + std::to_string(i + 1));
    for (const std::unique_ptr<ObjectWipeTower> &tower : print.object_wipe_towers())
        CHECK(tower->instance->model_instance->get_object()->name != "cube0");
}

// ---------------------------------------------------------------------------------------------
// Arrange with per-object towers (owner hand test 2026-11-27: Arrange and Plate > Arrange pushed the other copies onto
// new plates). The arrange is run as the CLI and ArrangeJob run it for a by-object plate: the items from
// get_instance_arrange_poly, the by-object clearance, the bed exclusion zones as fixed items (and on the H2D the bed
// clipped to what both nozzles reach, "Avoid nozzle reach zones"); then the plate is planned from the arranged copies.
// ---------------------------------------------------------------------------------------------

namespace {

enum class TowerRoom { Units, OldInflation };

// Arranges every copy of `model` for a by-object plate of `m`; moves the copies (bed 0 only) and returns the items.
ArrangePolygons arrange_by_object(Model &model, const DynamicPrintConfig &cfg, const Machine &m, TowerRoom room)
{
    ArrangePolygons selected, unselected;
    for (ModelObject *object : model.objects)
        for (ModelInstance *instance : object->instances) {
            ArrangePolygon ap = get_instance_arrange_poly(instance, cfg);
            ap.itemid         = int(selected.size());
            if (room == TowerRoom::Units)
                reserve_object_prime_tower(ap, *object, cfg);
            selected.push_back(std::move(ap));
        }
    // The bed exclusion zones (the X1C's cutter corner), as PartPlateList::preprocess_exclude_areas adds them.
    if (const auto *zone = cfg.option<ConfigOptionPoints>("bed_exclude_area"); zone != nullptr && zone->values.size() >= 3)
        for (int bed = 0; bed < 8; ++bed) {
            ArrangePolygon ap;
            for (const Vec2d &p : zone->values)
                ap.poly.contour.points.emplace_back(scaled(p.x()), scaled(p.y()));
            ap.is_virt_object = true;
            ap.bed_idx        = bed;
            ap.height         = 1;
            ap.name           = "ExcludedRegion";
            unselected.push_back(std::move(ap));
        }

    ArrangeParams params;
    params.parallel                = false;
    params.is_seq_print            = true;
    params.clearance_height_to_rod = cfg.opt_float("extruder_clearance_height_to_rod");
    params.clearance_height_to_lid = cfg.opt_float("extruder_clearance_height_to_lid");
    params.clearance_radius        = sequential_clearance_radius(cfg);
    params.printable_height        = cfg.opt_float("printable_height");
    params.nozzle_height           = cfg.opt_float("nozzle_height");
    params.min_obj_distance        = 0;
    if (const auto *pos = cfg.option<ConfigOptionPoint>("best_object_pos"))
        params.align_center = pos->value;
    params.bed_shrink_x = BED_SHRINK_SEQ_PRINT;
    params.bed_shrink_y = BED_SHRINK_SEQ_PRINT;
    arrangement::update_arrange_params(params, &cfg, selected);
    arrangement::update_selected_items_inflation(selected, &cfg, params);
    arrangement::update_unselected_items_inflation(unselected, &cfg, params);
    if (room == TowerRoom::OldInflation)
        // PR 3/PR 5: every multi-colour item grown on all sides by its whole tower, on top of half the clearance.
        for (ArrangePolygon &ap : selected) {
            const WipeTowerFootprint tower = estimate_wipe_tower_footprint(cfg, WipeTowerType::Type1, { 0, 1 }, 0.2, ap.height);
            ap.inflation += scaled<coord_t>(std::max(tower.width, tower.depth) + 2. * tower.brim_width + 5.);
        }
    Points bed = arrangement::get_shrink_bedpts(&cfg, params);
    if (&m == &H2D) {
        // Left nozzle X 0..325, right 25..350.
        auto rect = [](double x0, double x1) { return Pointfs{ Vec2d(x0, 0), Vec2d(x1, 0), Vec2d(x1, 320), Vec2d(x0, 320) }; };
        REQUIRE(arrangement::clip_bed_to_nozzle_reach(bed, compute_extruder_areas(rect(0, 350), { rect(0, 325), rect(25, 350) }, {}),
                                                       scaled(std::max(0.f, -std::min(params.bed_shrink_x, params.bed_shrink_y)))));
    }
    arrangement::arrange(selected, unselected, bed, params);
    for (ArrangePolygon &ap : selected)
        if (ap.bed_idx == 0)
            ap.apply();
    return selected;
}

// `count` 20 x 20 x 10 mm cubes (taller than the nozzle, so the full by-object clearance applies), 2-colour unless
// `colours` says otherwise, all stacked at the bed centre before the arrange.
void add_tall_cubes(Model &model, const Machine &m, size_t count, int colours = 2)
{
    for (size_t i = 0; i < count; ++i)
        place(add_cube(model, "cube" + std::to_string(i), colours, Vec3f(1.f, 1.f, 0.5f)), m.bed_center);
}

} // namespace

TEST_CASE("Object towers: arrange keeps the copies and their towers on one plate", "[ObjectTowers]")
{
    for (const Machine *m : { &X1C, &H2D }) {
        for (size_t count : { size_t(2), size_t(3), size_t(4) }) {
            DYNAMIC_SECTION(m->printer << ", " << count << " copies")
            {
                Model model;
                add_tall_cubes(model, *m, count);
                const DynamicPrintConfig cfg   = machine_config(*m, true);
                const ArrangePolygons    items = arrange_by_object(model, cfg, *m, TowerRoom::Units);
                for (const ArrangePolygon &ap : items) {
                    INFO(ap.name);
                    CHECK(ap.bed_idx == 0);
                }
                // The slicer finds a clear spot beside every copy for its tower, and the plate validates.
                Print                              print;
                std::vector<StringObjectException> warnings;
                const StringObjectException        error = apply_validate(print, model, cfg, *m, &warnings);
                INFO(error.string);
                CHECK(error.string.empty());
                const ObjectTowerPlan plan = print.plan_object_towers();
                REQUIRE(plan.towers.size() == count);
                std::string notices;
                for (const std::string &w : plan.warnings)
                    notices += w + "; ";
                INFO(notices);
                CHECK(plan.warnings.empty());
                for (const ObjectTowerPlacement &t : plan.towers)
                    CHECK(t.placed);
            }
        }
    }
}

TEST_CASE("Object towers: the old all-round growth sent the copies to other plates (X1C)", "[ObjectTowers]")
{
    // The root cause of the owner's finding: a 20 mm copy grown by ~34 mm of clearance and ~45 mm of tower on every side
    // is ~180 mm wide, so a 256 mm bed takes one of them.
    Model model;
    add_tall_cubes(model, X1C, 3);
    const ArrangePolygons items = arrange_by_object(model, machine_config(X1C, true), X1C, TowerRoom::OldInflation);
    int beds = 0;
    for (const ArrangePolygon &ap : items)
        beds = std::max(beds, ap.bed_idx + 1);
    CHECK(beds > 1);
}

TEST_CASE("Object towers: arrange reserves no tower room where none prints", "[ObjectTowers]")
{
    const DynamicPrintConfig on = machine_config(X1C, true);
    Model model;
    add_tall_cubes(model, X1C, 1);
    ModelObject   &object = *model.objects.front();
    ArrangePolygon plain  = get_instance_arrange_poly(object.instances.front(), on);
    const double   area   = std::abs(plain.poly.contour.area());

    SECTION("2-colour copy, setting on: the item becomes the copy and its tower")
    {
        ArrangePolygon ap = plain;
        REQUIRE(reserve_object_prime_tower(ap, object, on));
        CHECK(std::abs(ap.poly.contour.area()) > 2. * area);
        // The copy is still inside its unit.
        CHECK(diff(Polygons{ plain.poly.contour }, Polygons{ ap.poly.contour }).empty());
    }
    SECTION("setting off")
    {
        ArrangePolygon ap = plain;
        CHECK_FALSE(reserve_object_prime_tower(ap, object, machine_config(X1C, false)));
        CHECK(ap.poly.contour.points == plain.poly.contour.points);
    }
    SECTION("object opted out")
    {
        object.config.set_key_value("object_prime_tower", new ConfigOptionBool(false));
        ArrangePolygon ap = plain;
        CHECK_FALSE(reserve_object_prime_tower(ap, object, on));
    }
    SECTION("single-colour copy")
    {
        object.config.set("sparse_infill_filament", 1);
        object.config.set("solid_infill_filament", 1);
        ArrangePolygon ap = plain;
        CHECK_FALSE(reserve_object_prime_tower(ap, object, on));
    }
    SECTION("a copy in one filament by its own extruder: that replaces the global feature filaments, as slicing does")
    {
        // The process prints walls in 1 and infill in 2 (two colours for an object without filament settings of its
        // own); this object only sets its filament to 2, which then prints every feature: one filament, no tower.
        DynamicPrintConfig two = on;
        two.set_key_value("sparse_infill_filament", new ConfigOptionInt(2));
        two.set_key_value("solid_infill_filament", new ConfigOptionInt(2));
        for (const char *key : { "wall_filament", "sparse_infill_filament", "solid_infill_filament" })
            object.config.erase(key);
        object.config.set("extruder", 2);
        ArrangePolygon ap = plain;
        CHECK_FALSE(reserve_object_prime_tower(ap, object, two));
        // The same object with no filament of its own follows the process: two colours, a tower.
        object.config.erase("extruder");
        ArrangePolygon ap2 = plain;
        CHECK(reserve_object_prime_tower(ap2, object, two));
    }
    SECTION("a dragged tower is reserved where it was dragged")
    {
        set_tower_offset(object, Vec2d(-60., 0.));
        ArrangePolygon ap = plain;
        REQUIRE(reserve_object_prime_tower(ap, object, on));
        CHECK(get_extents(ap.poly.contour).min.x() < get_extents(plain.poly.contour).min.x() - scaled(30.));
    }
}

// Owner hand test 2026-11-27 (objtowers3_error.3mf, plate 1): three tall two-part copies on the U1, each a pair of 33 mm
// cubes in filaments 2 and 1, with dragged towers. The middle copy's dragged tower was too close to another copy, so it
// was placed automatically, behind the copy. Every unit was clear in X/Y, but the copies reach above the rod (26 mm)
// and the tower widened that copy's Y band onto both neighbours' clearance: each then had to print before the other,
// and validate refused the plate ("Assembly is too tall, and collisions will be caused"). The planner now keeps a tall
// copy's tower off such spots (another side, or no tower with the notice), and real conflicts stay flagged.
namespace {

ModelObject *add_assembly(Model &model, const std::string &name, const Vec2d &pos, const Vec2d &tower_offset)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    for (int side : { 1, -1 }) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(1.65f); // 33 mm
        cube.translate(-cube.bounding_box().center().cast<float>());
        ModelVolume *volume = object->add_volume(cube);
        volume->set_offset(Vec3d(17. * side, 0., 0.));
        volume->config.set("extruder", side > 0 ? 2 : 1);
    }
    object->config.set("extruder", 2);
    if (tower_offset != Vec2d::Zero())
        set_tower_offset(*object, tower_offset);
    place(object, pos);
    return object;
}

DynamicPrintConfig owner_u1_config()
{
    DynamicPrintConfig cfg = machine_config(U1, true);
    // The owner's purge volumes (filament 1 -> 2: 203, 2 -> 1: 654 mm3, multiplier 1): the towers' size.
    cfg.set_deserialize_strict({ { "flush_volumes_matrix", "0,203,654,0" }, { "flush_multiplier", "1" } });
    return cfg;
}

} // namespace

TEST_CASE("Object towers: a tall copy's tower does not break the rod order (owner's three U1 copies)", "[ObjectTowers]")
{
    const DynamicPrintConfig cfg = owner_u1_config();
    REQUIRE(cfg.opt_float("extruder_clearance_height_to_rod") < 33.);

    SECTION("the owner's layout slices: no rod conflict, and a copy left without a tower says so")
    {
        Model model;
        add_assembly(model, "AssemblyA", { 90.1315, 25.0968 }, { -78.9164, -10.8642 });
        add_assembly(model, "AssemblyB", { 225.4107, 133.9143 }, { -77.9489, -18.4743 });
        add_assembly(model, "AssemblyC", { 45.5402, 241.5359 }, { 50.5761, -12.7808 });
        Print                              print;
        std::vector<StringObjectException> warnings;
        const StringObjectException        error = apply_validate(print, model, cfg, U1, &warnings);
        INFO(error.string);
        CHECK(error.string.empty());
        const ObjectTowerPlan plan = print.plan_object_towers();
        REQUIRE(plan.towers.size() == 3);
        // A and B keep their towers (B on its left, slid back, clear of A). C then has no spot: its right side is in
        // B's tower's clearance, left and back are off the bed, and in front its tower would put C and B in each
        // other's rod band. It prints without one, with the notice, instead of the plate being refused.
        CHECK(plan.towers[0].placed);
        CHECK(plan.towers[1].placed);
        size_t unplaced = 0;
        for (const ObjectTowerPlacement &t : plan.towers)
            unplaced += t.placed ? 0 : 1;
        size_t no_room = 0;
        for (const std::string &w : plan.warnings)
            no_room += w.find("no room") != std::string::npos ? 1 : 0;
        CHECK(no_room == unplaced);
    }
    SECTION("copies that really collide are still refused")
    {
        Model model;
        add_assembly(model, "AssemblyA", { 90., 40. }, Vec2d::Zero());
        add_assembly(model, "AssemblyB", { 150., 80. }, Vec2d::Zero());
        Print                       print;
        const StringObjectException error = apply_validate(print, model, cfg, U1);
        CHECK_FALSE(error.string.empty());
    }
}

// ---- the object brims beside a tower that changed after slicing ----

namespace {

// Two objects that change the filament on every layer and, 2 mm left of the prime tower's brim, "part" with a brim of 6 mm. A
// re-slice changes the settings or the model and applies them to the same Print, as the application does.
struct TowerNeighbour
{
    const Machine     &machine;
    DynamicPrintConfig config;
    Model              model;

    TowerNeighbour(const Machine &m, const std::string &wall) : machine(m), config(machine_config(m, false, false))
    {
        config.set_deserialize_strict({ { "wipe_tower_wall_type", wall }, { "wipe_tower_x", 120 }, { "wipe_tower_y", 120 }, { "prime_tower_width", 35 },
                                        { "prime_tower_brim_width", 3 }, { "skirt_loops", 1 }, { "enable_support", 0 }, { "brim_type", "no_brim" } });
        add("cube", { 20., 20., 2. }, { 60., 60. }, 1);
        add("pillar", { 6., 6., 2. }, { 180., 60. }, 2);
        ModelObject *part = add("part", { 10., 40., 2. }, { 105., 118. }, 1);
        part->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
        part->config.set_key_value("brim_width", new ConfigOptionFloat(6.));
        part->config.set_key_value("brim_object_gap", new ConfigOptionFloat(0.));
    }

    ModelObject *add(const std::string &name, const Vec3d &size, const Vec2d &at, int filament)
    {
        ModelObject *object = model.add_object();
        object->name        = name;
        object->add_volume(make_cube(size.x(), size.y(), size.z()));
        object->volumes.front()->config.set("extruder", filament);
        object->add_instance()->set_offset(Vec3d(at.x(), at.y(), 0.));
        object->ensure_on_bed();
        return object;
    }

    std::string gcode(Print &print)
    {
        print.is_BBL_printer() = machine.bbl;
        print.apply(model, config);
        return Test::gcode(print);
    }
};

// The extruding moves of the brims, and everything but the header's time stamp.
struct BrimAndGcode
{
    std::vector<std::string> brim;
    std::vector<std::string> all;

    explicit BrimAndGcode(const std::string &gcode)
    {
        const std::string  tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
        std::istringstream in(gcode);
        bool               in_brim = false;
        for (std::string line; std::getline(in, line);) {
            if (line.find("generated by") != std::string::npos)
                continue;
            all.push_back(line);
            if (const size_t at = line.find(tag); at != std::string::npos)
                in_brim = line.compare(at + tag.size(), 4, "Brim") == 0;
            else if (in_brim && line.rfind("G1 ", 0) == 0 && line.find(" E") != std::string::npos)
                brim.push_back(line);
        }
    }
};

struct TowerChange
{
    std::string                           name;
    std::function<void(TowerNeighbour &)> before;
    std::function<void(TowerNeighbour &)> after;
};

std::vector<TowerChange> tower_changes()
{
    const auto set = [](std::initializer_list<std::pair<std::string, std::string>> values) {
        return [values = std::vector<std::pair<std::string, std::string>>(values)](TowerNeighbour &plate) {
            for (const auto &[key, value] : values)
                plate.config.set_deserialize_strict(key, value);
        };
    };
    const auto none = [](TowerNeighbour &) {};
    const auto more_flush = [](TowerNeighbour &plate) {
        for (double &v : plate.config.option<ConfigOptionFloats>("flush_volumes_matrix")->values)
            v *= 3.;
    };
    return {
        { "moved away", none, set({ { "wipe_tower_x", "124" } }) },
        { "moved closer", set({ { "wipe_tower_x", "124" } }), set({ { "wipe_tower_x", "120" } }) },
        { "moved along y", none, set({ { "wipe_tower_y", "135" } }) },
        { "turned", none, set({ { "wipe_tower_rotation_angle", "10" } }) },
        { "turned and moved", none, set({ { "wipe_tower_rotation_angle", "10" }, { "wipe_tower_x", "124" } }) },
        { "brim width", none, set({ { "prime_tower_brim_width", "1" } }) },
        { "width", none, set({ { "prime_tower_width", "50" } }) },
        { "wall type", none, set({ { "wipe_tower_wall_type", "cone" } }) },
        { "switched off", none, set({ { "enable_prime_tower", "0" } }) },
        { "switched on", set({ { "enable_prime_tower", "0" } }), set({ { "enable_prime_tower", "1" } }) },
        { "prime volume", none, set({ { "prime_volume", "60" } }) },
        { "flush volumes", none, more_flush },
        { "flush into infill", none, [](TowerNeighbour &plate) {
              plate.model.objects.front()->config.set_key_value("flush_into_infill", new ConfigOptionBool(true)); } },
        { "flush into the first object", more_flush, [](TowerNeighbour &plate) {
              plate.model.objects.front()->config.set_key_value("flush_into_objects", new ConfigOptionBool(true)); } },
        { "one filament left", none, [](TowerNeighbour &plate) { plate.model.objects[1]->volumes.front()->config.set("extruder", 1); } },
        { "second filament on another object", none, [](TowerNeighbour &plate) {
              plate.model.objects[0]->volumes.front()->config.set("extruder", 2); } },
        { "part in the other filament", none, [](TowerNeighbour &plate) {
              plate.model.objects[2]->volumes.front()->config.set("extruder", 2); } },
        { "support filament", none, [](TowerNeighbour &plate) { plate.config.set_deserialize_strict("filament_soluble", "0,1"); } },
        { "taller object", none, [](TowerNeighbour &plate) {
              plate.model.objects[1]->instances.front()->set_scaling_factor(Vec3d(1., 1., 4.));
              plate.model.objects[1]->ensure_on_bed(); } },
        { "part moved", none, [](TowerNeighbour &plate) {
              plate.model.objects[2]->instances.front()->set_offset(Vec3d(107., 118., 0.));
              plate.model.objects[2]->ensure_on_bed(); } },
    };
}

} // namespace

namespace {

void check_reslice(const Machine &machine, const std::string &wall, const TowerChange &change)
{
    CAPTURE(machine.printer, wall, change.name);
    TowerNeighbour plate(machine, wall);
    Print          print;
    change.before(plate);
    const BrimAndGcode first(plate.gcode(print));
    change.after(plate);
    const bool moved = change.name.rfind("moved", 0) == 0;
    if (moved) {
        // Nothing of the objects is made again.
        print.apply(plate.model, plate.config);
        CHECK(print.is_step_done(posPerimeters));
        CHECK(print.is_step_done(posInfill));
        CHECK(print.is_step_done(posSupportMaterial));
        CHECK_FALSE(print.is_step_done(psSkirtBrim));
    }
    const BrimAndGcode again(plate.gcode(print));
    Print              fresh_print;
    const BrimAndGcode fresh(plate.gcode(fresh_print));
    REQUIRE_FALSE(fresh.brim.empty());
    // The plate is laid out so that a move shows.
    if (moved)
        CHECK((first.brim != fresh.brim));
    CHECK((again.brim == fresh.brim));
    // The whole print, too: the skirt goes around the tower.
    const auto differ = std::mismatch(again.all.begin(), again.all.end(), fresh.all.begin(), fresh.all.end());
    CHECK((differ.first == again.all.end() ? "(end)" : *differ.first) == (differ.second == fresh.all.end() ? "(end)" : *differ.second));
}

} // namespace

TEST_CASE("A re-slice after the prime tower moved lays the object brims of a fresh slice", "[WipeTower][Brim][TowerBrim][Regression]")
{
    for (const TowerChange &change : tower_changes()) {
        if (change.name == "moved closer") {
            check_reslice(X1C, "rib", change);
            check_reslice(U1, "rectangle", change);
        } else if (change.name == "flush into the first object")
            check_reslice(Voron, "rib", change);
    }
}

TEST_CASE("A re-slice after any change of the prime tower lays the object brims of a fresh slice", "[WipeTower][Brim][TowerBrim][Regression][slow]")
{
    const Machine    &machine = *GENERATE(&X1C, &U1, &Voron);
    const std::string wall    = GENERATE(as<std::string>{}, "rectangle", "rib");
    for (const TowerChange &change : tower_changes())
        check_reslice(machine, wall, change);
}

namespace {

// The lines the G-code prints for a role ("Prime tower", "Brim") on the lowest layer that has any near `where`, on the bed.
Polylines bed_lines(const std::string &gcode, const std::string &role, const BoundingBoxf &where)
{
    const std::string          tag = GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    std::map<int, Polylines>   lines;
    bool                       in_role = false;
    GCodeReader                reader;
    reader.parse_buffer(gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string comment(line.comment());
        if (comment.rfind(tag, 0) == 0)
            in_role = comment.substr(tag.size()) == role;
        else if (in_role && line.extruding(self) && line.dist_XY(self) > EPSILON) {
            const Vec2d from(self.x(), self.y()), to(line.new_X(self), line.new_Y(self));
            if (where.contains(from) && where.contains(to))
                lines[int(std::lround(100. * self.z()))].push_back(Polyline(Points{ Point::new_scale(from), Point::new_scale(to) }));
        }
    });
    return lines.empty() ? Polylines() : lines.begin()->second;
}

// How far the middle of the closest brim line is from the middle of the prime tower's outermost line, both as printed;
// negative inside the tower. For G-code without arcs, which would be measured to their chords.
double brim_to_tower(const std::string &gcode, const BoundingBoxf &where = BoundingBoxf(Vec2d(80., 90.), Vec2d(230., 230.)))
{
    const Polylines    tower = bed_lines(gcode, "Prime tower", where), brim = bed_lines(gcode, "Brim", where);
    REQUIRE_FALSE(tower.empty());
    REQUIRE_FALSE(brim.empty());
    // The tower without the gaps in its wall and between its lines. More would round the corners at its ribs.
    constexpr double CLOSE = 0.5;
    const Polygons   grown = offset(tower, float(scale_(CLOSE)), jtRound);
    Polygons         around;
    for (const ExPolygon &area : union_ex(grown))
        around.push_back(area.contour);
    const auto free_at = [&](double gap) { // no brim line closer than this
        return intersection_pl(brim, offset(around, float(scale_(gap - CLOSE)), jtRound)).empty();
    };
    double free = -8., touching = 8.;
    REQUIRE(free_at(free));
    while (touching - free > 0.01)
        (free_at(0.5 * (free + touching)) ? free : touching) = 0.5 * (free + touching);
    return free;
}

// The brim of "part" is wider than its distance to the tower. It ends at the tower's outermost line, so its own outer line
// lies half a line outside that.
void check_brim_ends_at_tower(TowerNeighbour &plate, double brim_width = 8.)
{
    plate.model.objects[2]->config.set_key_value("brim_width", new ConfigOptionFloat(brim_width));
    plate.config.set_deserialize_strict("enable_arc_fitting", "0");
    Print        print;
    const double gap = brim_to_tower(plate.gcode(print));
    CAPTURE(gap);
    REQUIRE(print.has_wipe_tower());
    CHECK(gap > 0.1);
    CHECK(gap < 0.6);
}

} // namespace

TEST_CASE("An object's brim ends at the outermost line of the prime tower", "[WipeTower][Brim][TowerBrim][Regression]")
{
    const Machine    &machine = *GENERATE(&X1C, &H2D, &U1, &Voron);
    const std::string wall    = GENERATE(as<std::string>{}, "rectangle", "rib", "cone");
    const std::string brim    = GENERATE(as<std::string>{}, "0", "3");
    if (machine.bbl && wall == "cone")
        return; // a Type 1 tower has none
    CAPTURE(machine.printer, wall, brim);
    TowerNeighbour plate(machine, wall);
    plate.config.set_deserialize_strict("prime_tower_brim_width", brim);
    check_brim_ends_at_tower(plate);
}

TEST_CASE("Every kind of brim ends at a prime tower without a brim", "[WipeTower][Brim][TowerBrim][Regression]")
{
    const Machine &machine = *GENERATE(&X1C, &U1);
    TowerNeighbour plate(machine, "rectangle");
    plate.config.set_deserialize_strict("prime_tower_brim_width", "0");
    ModelObject *part = plate.model.objects[2];
    SECTION("ears") { part->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btEar)); }
    SECTION("outer and inner") { part->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterAndInner)); }
    SECTION("painted ears") {
        part->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btPainted));
        part->brim_points.emplace_back(10.f, 5.f, -0.01f, 8.f); // on the side next to the tower
    }
    CAPTURE(machine.printer);
    check_brim_ends_at_tower(plate);
}

TEST_CASE("An object's brim ends at a turned prime tower without a brim", "[WipeTower][Brim][TowerBrim][Regression]")
{
    const std::string wall = GENERATE(as<std::string>{}, "rectangle", "rib", "cone");
    CAPTURE(wall);
    TowerNeighbour plate(U1, wall);
    plate.config.set_deserialize_strict({ { "prime_tower_brim_width", "0" }, { "wipe_tower_rotation_angle", "10" }, { "wipe_tower_x", "124" } });
    check_brim_ends_at_tower(plate, 12.);
}

// Such a tower stands clear of its copy's brim width, which a painted ear, as an automatic brim, can go beyond.
TEST_CASE("A brim wider than set ends at the copy's own prime tower", "[WipeTower][Brim][TowerBrim][ObjectTowers][Regression]")
{
    const Machine &machine = *GENERATE(&X1C, &U1, &Voron);
    const std::string brim = GENERATE(as<std::string>{}, "0", "3");
    CAPTURE(machine.printer, brim);
    DynamicPrintConfig config = machine_config(machine, true);
    config.set_deserialize_strict({ { "brim_type", "no_brim" }, { "skirt_loops", 0 }, { "prime_tower_brim_width", brim }, { "enable_arc_fitting", 0 } });
    Model model;
    add_row(model, machine, { 2, 2 }, 100.);
    ModelObject *object = model.objects.front();
    object->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btPainted));
    object->config.set_key_value("brim_width", new ConfigOptionFloat(5.));
    object->config.set_key_value("brim_object_gap", new ConfigOptionFloat(0.));
    for (const Vec2f &side : { Vec2f(10.f, 0.f), Vec2f(-10.f, 0.f), Vec2f(0.f, 10.f), Vec2f(0.f, -10.f) })
        object->brim_points.emplace_back(side.x(), side.y(), -0.51f, 14.f);
    Print print;
    print.is_BBL_printer() = machine.bbl;
    print.apply(model, config);
    const double gap = brim_to_tower(Test::gcode(print), BoundingBoxf(Vec2d(5., 5.), Vec2d(295., 295.)));
    CAPTURE(gap);
    REQUIRE(print.object_wipe_towers().size() == 2);
    CHECK(gap > 0.1);
    CHECK(gap < 0.5);
}

// The tower's lowest printed layer is not its lowest planned one, whose wall has no brim round it.
TEST_CASE("An object's brim ends at a prime tower that skips its first layers", "[WipeTower][Brim][TowerBrim][Regression]")
{
    const Machine    &machine = *GENERATE(&X1C, &U1);
    const std::string wall    = GENERATE(as<std::string>{}, "rectangle", "rib");
    CAPTURE(machine.printer, wall);
    TowerNeighbour plate(machine, wall);
    plate.config.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", "1" }, { "timelapse_type", "0" }, { "bottom_shell_layers", "3" }, { "top_shell_layers", "2" },
                                          { "wipe_tower_x", "126" } }); // the nozzle comes down to it beside the part
    // The second filament comes only with the sparse infill, above the bottom layers.
    plate.model.objects[1]->volumes.front()->config.set("extruder", 1);
    plate.model.objects[0]->config.set("sparse_infill_filament", 2);
    check_brim_ends_at_tower(plate, 14.);
}

TEST_CASE("A re-slice after a per-object prime tower changed lays the object brims of a fresh slice", "[WipeTower][Brim][TowerBrim][ObjectTowers][Regression]")
{
    const Machine &machine = *GENERATE(&X1C, &U1);
    for (const std::string change : { "copy moved", "tower offset", "brim width", "tower width", "off", "on" }) {
        CAPTURE(machine.printer, change);
        DynamicPrintConfig config = machine_config(machine, change != "on");
        config.set_deserialize_strict({ { "brim_type", "outer_only" }, { "brim_width", 6 }, { "brim_object_gap", 0 } });
        Model model;
        add_row(model, machine, { 2, 2 }, 100.);
        Print      print;
        const auto slice = [&](Print &p) {
            p.is_BBL_printer() = machine.bbl;
            p.apply(model, config);
            return BrimAndGcode(Test::gcode(p));
        };
        slice(print);
        if (change == "copy moved")
            model.objects.back()->instances.front()->set_offset(model.objects.back()->instances.front()->get_offset() + Vec3d(7., 3., 0.));
        else if (change == "tower offset")
            model.objects.front()->config.set_key_value("prime_tower_offset_y", new ConfigOptionFloat(5.));
        else if (change == "brim width")
            config.set_deserialize_strict("prime_tower_brim_width", "1");
        else if (change == "tower width")
            config.set_deserialize_strict("prime_tower_width", "45");
        else
            config.set_deserialize_strict("prime_tower_per_object", change == "on" ? "1" : "0");
        const BrimAndGcode again = slice(print);
        Print              fresh_print;
        const BrimAndGcode fresh = slice(fresh_print);
        REQUIRE_FALSE(fresh.brim.empty());
        CHECK((again.brim == fresh.brim));
        CHECK((again.all == fresh.all));
    }
}

// Flush into infill / objects needs the plate's tower. In a copy's own turn nothing is flushed into it, yet the tool order
// left out the filaments of all it might have taken: the second object printed in the first one's.
TEST_CASE("By object without a plate tower, flush into infill and objects changes no filament", "[ObjectTowers][FlushInto]")
{
    // Extruding moves per block, tool and feature, the prime tower's left out.
    using Uses             = std::map<std::tuple<size_t, int, std::string>, size_t>;
    const auto uses_of     = [](const std::string &gcode) {
        Uses               out;
        size_t             block = 0;
        int                tool  = 0;
        std::string        type;
        std::istringstream lines(gcode);
        for (std::string line; std::getline(lines, line);) {
            if (line.find("move to origin position for next object") != std::string::npos)
                ++block;
            if (line.rfind(";TYPE:", 0) == 0 || line.rfind("; FEATURE:", 0) == 0)
                type = line.substr(line.find(':') + 1);
            else if (line.size() > 1 && line[0] == 'T' && line[1] >= '0' && line[1] <= '9') {
                if (const int t = std::atoi(line.c_str() + 1); t < 2) // Bambu templates use T255 and T1000
                    tool = t;
            } else if (line.rfind("G1 ", 0) == 0 && line.find(" X") != std::string::npos && line.find(" E") != std::string::npos &&
                       line.find(" E-") == std::string::npos && type.find("rime tower") == std::string::npos && !type.empty() &&
                       type.find("Custom") == std::string::npos)
                ++out[{ block, tool, type }];
        }
        return out;
    };
    const Machine *machine    = GENERATE(&U1, &X1C);
    const bool     per_object = GENERATE(false, true);
    INFO(machine->printer << ", prime tower per object " << per_object);
    const auto slice = [&](const char *key) {
        Print print;
        Model model;
        // One object of two colours, and one all in filament 2.
        add_row(model, *machine, { 2, 2 }, 110.);
        model.objects.back()->config.set("wall_filament", 2);
        DynamicPrintConfig cfg = machine_config(*machine, per_object, true, per_object);
        // One shell layer each, so the 1 mm cubes have sparse infill for a flush to take.
        cfg.set_deserialize_strict({ { "flush_into_support", "0" }, { "sparse_infill_density", "20%" },
                                     { "top_shell_layers", "1" }, { "bottom_shell_layers", "1" },
                                     { "top_shell_thickness", "0" }, { "bottom_shell_thickness", "0" } });
        if (key != nullptr)
            cfg.set_deserialize_strict({ { key, "1" } });
        process(print, model, cfg, *machine);
        REQUIRE_FALSE(print.has_wipe_tower());
        CHECK(print.object_wipe_towers().size() == (per_object ? 1 : 0));
        return uses_of(Test::gcode(print));
    };
    const Uses off = slice(nullptr);
    size_t     first[2] = { 0, 0 }, second[2] = { 0, 0 }, sparse = 0;
    for (const auto &[use, moves] : off) {
        (std::get<0>(use) == 0 ? first : second)[std::get<1>(use)] += moves;
        if (std::get<2>(use).find("Sparse infill") != std::string::npos)
            sparse += moves;
    }
    REQUIRE(sparse > 0);
    CHECK(first[0] > 0);
    CHECK(first[1] > 0);
    CHECK(second[0] == 0);
    CHECK(second[1] > 0);
    CHECK(slice("flush_into_objects") == off);
    CHECK(slice("flush_into_infill") == off);
}

// The same by layer: a nozzle per filament, a Bambu chute, and one extruder for all filaments.
TEST_CASE("By layer without a tower, flush into infill and objects changes no filament", "[FlushInto]")
{
    // Extruding moves per tool and feature.
    using Uses         = std::map<std::pair<int, std::string>, size_t>;
    const auto uses_of = [](const std::string &gcode) {
        Uses               out;
        int                tool = 0;
        std::string        type;
        std::istringstream lines(gcode);
        for (std::string line; std::getline(lines, line);) {
            if (line.rfind(";TYPE:", 0) == 0 || line.rfind("; FEATURE:", 0) == 0)
                type = line.substr(line.find(':') + 1);
            else if (line.size() > 1 && line[0] == 'T' && line[1] >= '0' && line[1] <= '9') {
                if (const int t = std::atoi(line.c_str() + 1); t < 2) // Bambu templates use T255 and T1000
                    tool = t;
            } else if (line.rfind("G1 ", 0) == 0 && line.find(" X") != std::string::npos && line.find(" E") != std::string::npos &&
                     line.find(" E-") == std::string::npos && !type.empty() && type.find("Custom") == std::string::npos)
                ++out[{ tool, type }];
        }
        return out;
    };
    const Machine *machine = GENERATE(&U1, &X1C, &Voron);
    // Infill filaments; the walls print in filament 1, or in 2 as well for the last cube.
    const auto plate = GENERATE(table<std::string, std::vector<int>, bool>({
        { "one object of two colours", { 2 }, false },
        { "two objects of one colour each", { 1, 2 }, true },
        { "two objects, filament 2 in the infill of one", { 1, 2 }, false } }));
    INFO(machine->printer << ", " << std::get<0>(plate));
    const auto slice = [&](const char *key) {
        Print print;
        Model model;
        add_row(model, *machine, std::get<1>(plate), 60.);
        if (std::get<2>(plate))
            model.objects.back()->config.set("wall_filament", 2);
        DynamicPrintConfig cfg = machine_config(*machine, false, false, false);
        // One shell layer each, so the 1 mm cubes have sparse infill for a flush to take.
        cfg.set_deserialize_strict({ { "flush_into_support", "0" }, { "sparse_infill_density", "20%" },
                                     { "top_shell_layers", "1" }, { "bottom_shell_layers", "1" },
                                     { "top_shell_thickness", "0" }, { "bottom_shell_thickness", "0" } });
        if (key != nullptr)
            cfg.set_deserialize_strict({ { key, "1" } });
        process(print, model, cfg, *machine);
        REQUIRE_FALSE(print.has_wipe_tower());
        return uses_of(Test::gcode(print));
    };
    const Uses off       = slice(nullptr);
    size_t     moves[2]  = { 0, 0 }, sparse[2] = { 0, 0 };
    for (const auto &[use, count] : off) {
        REQUIRE(use.first < 2);
        moves[use.first] += count;
        if (use.second.find("Sparse infill") != std::string::npos)
            sparse[use.first] += count;
    }
    CHECK(moves[0] > 0);
    CHECK(moves[1] > 0);
    CHECK(sparse[1] > 0);
    CHECK(slice("flush_into_objects") == off);
    CHECK(slice("flush_into_infill") == off);
}

// ---------------------------------------------------------------------------------------------
// "No sparse layers" by object: how far the head comes down beside a part already printed.
// ---------------------------------------------------------------------------------------------

namespace {

const Machine CC{ "Elegoo", "Elegoo Centauri Carbon 0.4 nozzle", "0.20mm Standard @Elegoo CC 0.4 nozzle", "Elegoo PLA @ECC", { 128., 128. }, { 30., 200. }, false };

// A 20 x 20 mm block: `base` mm in filament 1, then 1 mm with its halves in filaments 1 and 2. The first change of filament is
// `base` mm up; with 0 every layer has both.
ModelObject *add_two_colour_top(Model &model, const std::string &name, double base, const Vec2d &pos)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    const auto part = [object](const Vec3d &size, const Vec3d &at, int filament) {
        TriangleMesh box = make_cube(size.x(), size.y(), size.z());
        box.translate(at.cast<float>());
        ModelVolume *volume = object->add_volume(box);
        volume->name        = "part" + std::to_string(object->volumes.size());
        volume->config.set("extruder", filament);
    };
    if (base > 0.)
        part({ 20., 20., base }, { 0., 0., 0. }, 1);
    part({ 10., 20., 1. }, { 0., 0., base }, 1);
    part({ 10., 20., 1. }, { 10., 0., base }, 2);
    place(object, pos);
    return object;
}

// How far below the top of what its block has printed the prime tower is printed, at worst.
double tower_below_the_part(const std::string &block)
{
    bool               in_tower = false;
    double             z = 0., top = 0., worst = 0.;
    std::istringstream lines(block);
    for (std::string line; std::getline(lines, line);) {
        if (line.find("WIPE_TOWER_START") != std::string::npos)
            in_tower = true;
        else if (line.find("WIPE_TOWER_END") != std::string::npos)
            in_tower = false;
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        line.resize(std::min(line.size(), line.find(';')));
        if (const size_t at = line.find(" Z"); at != std::string::npos)
            z = std::atof(line.c_str() + at + 2);
        const size_t e = line.find(" E");
        if (e == std::string::npos || std::atof(line.c_str() + e + 2) <= 0. || (line.find(" X") == std::string::npos && line.find(" Y") == std::string::npos))
            continue;
        if (in_tower)
            worst = std::max(worst, top - z);
        else
            top = std::max(top, z);
    }
    return worst;
}

std::string printed_lines(const std::string &gcode)
{
    std::string        out;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);)
        if (!line.empty() && line.front() != ';')
            out += line + "\n";
    return out;
}

bool noticed_no_sparse_layers(const Print &print)
{
    for (PrintStep step : { psWipeTower, psSkirtBrim })
        for (const PrintStateBase::Warning &w : print.step_state_with_warnings(step).warnings)
            if (w.current && w.message.find("No sparse layers") != std::string::npos)
                return true;
    return false;
}

} // namespace

TEST_CASE("Object towers: No sparse layers does not take the head down beside the object", "[ObjectTowers][NoSparseLayers]")
{
    for (const Machine *m : { &X1C, &U1, &CC, &Voron }) {
        DYNAMIC_SECTION(m->printer)
        {
            std::string printed[2];
            for (const bool no_sparse : { false, true }) {
                INFO("no sparse layers " << no_sparse);
                Print print;
                Model model;
                for (int i = 0; i < 2; ++i)
                    add_two_colour_top(model, "block" + std::to_string(i), 6., Vec2d(m->bed_center.x() - 55. + 110. * i, m->bed_center.y()));
                DynamicPrintConfig cfg = machine_config(*m, true);
                cfg.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", no_sparse ? "1" : "0" } });
                process(print, model, cfg, *m);
                REQUIRE(print.object_wipe_towers().size() == 2);
                const std::string gcode = Test::gcode(print);
                size_t            with_tower = 0;
                for (const std::string &block : blocks_of(gcode)) {
                    with_tower += count_of(block, TOWER_START) > 0 ? 1 : 0;
                    CHECK(tower_below_the_part(block) < 0.3);
                }
                CHECK(with_tower == 2);
                // The option has no effect, and that is said.
                CHECK(noticed_no_sparse_layers(print) == no_sparse);
                printed[no_sparse] = printed_lines(gcode);
            }
            CHECK(printed[0] == printed[1]);
        }
    }
}

TEST_CASE("Object towers: no notice when No sparse layers has nothing to leave out", "[ObjectTowers][NoSparseLayers]")
{
    // Both filaments on every layer, the first included (add_cube's bottom surface prints in the wall filament).
    Print print;
    Model model;
    for (int i = 0; i < 2; ++i)
        add_two_colour_top(model, "block" + std::to_string(i), 0., Vec2d(U1.bed_center.x() - 55. + 110. * i, U1.bed_center.y()));
    DynamicPrintConfig cfg = machine_config(U1, true);
    cfg.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", "1" } });
    process(print, model, cfg, U1);
    REQUIRE(print.object_wipe_towers().size() == 2);
    CHECK_FALSE(noticed_no_sparse_layers(print));
}

// One copy printed by object has the plate's tower, which "No sparse layers" does keep low: the same rule as by layer.
TEST_CASE("One object printed by object is kept clear of a low prime tower", "[ObjectTowers][NoSparseLayers]")
{
    for (const Machine *m : { &X1C, &U1, &CC }) {
        for (const bool by_object : { false, true }) {
            for (const bool per_object : { false, true }) {
                DYNAMIC_SECTION(m->printer << (by_object ? ", by object" : ", by layer") << (per_object ? ", tower per object" : ""))
                {
                    DynamicPrintConfig cfg = machine_config(*m, per_object, by_object);
                    cfg.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", "1" }, { "skirt_loops", "0" } });
                    // 8 mm from the tower.
                    {
                        Print print;
                        Model model;
                        add_two_colour_top(model, "block", 6., Vec2d(128., 128.));
                        cfg.set_deserialize_strict({ { "wipe_tower_x", 160. }, { "wipe_tower_y", 110. } });
                        const StringObjectException error = apply_validate(print, model, cfg, *m);
                        INFO(error.string);
                        CHECK(error.string.find("No sparse layers") != std::string::npos);
                        // Also where the check before slicing was not asked.
                        print.set_status_silent();
                        CHECK_THROWS_AS(print.process(), Slic3r::SlicingError);
                    }
                    // Far from the tower, and lower than the rod: the tower stays low.
                    {
                        Print print;
                        Model model;
                        add_two_colour_top(model, "block", 6., Vec2d(200., 60.));
                        cfg.set_deserialize_strict({ { "wipe_tower_x", 40. }, { "wipe_tower_y", 200. } });
                        process(print, model, cfg, *m);
                        REQUIRE(print.has_wipe_tower());
                        CHECK(tower_below_the_part(Test::gcode(print)) > 5.);
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Where a tower stands: clear of supports and raft, and room for the skirt.
// ---------------------------------------------------------------------------------------------

namespace {

// A 40 x 40 x 2 mm plate on a 10 x 10 mm foot 4 mm high, both halved in filaments 1 and 2. (Not lower: organic supports
// under an overhang 2 mm up fail at random, with or without a tower.)
void add_table(Model &model, const std::string &name, const Vec2d &pos)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    for (int filament : { 1, 2 })
        for (const auto &[half, z, height] : { std::make_tuple(5., 0., 4.), std::make_tuple(20., 4., 2.) }) {
            TriangleMesh box = make_cube(half, 2. * half, height);
            box.translate(Vec3f(filament == 1 ? float(-half) : 0.f, float(-half), float(z)));
            ModelVolume *volume = object->add_volume(box);
            volume->name        = "part" + std::to_string(object->volumes.size());
            volume->config.set("extruder", filament);
        }
    place(object, pos);
}

// The extruded lines of a feature by print height, bed coordinates (scaled), from Bambu and compatible tags.
std::map<int, Polylines> lines_of(const std::string &gcode, const std::string &feature)
{
    std::map<int, Polylines> out;
    std::string              type;
    double                   x = 0., y = 0., z = 0.;
    std::istringstream       lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind(";TYPE:", 0) == 0 || line.rfind("; FEATURE:", 0) == 0)
            type = line.substr(line.find(':') + 1);
        if (line.size() < 3 || line[0] != 'G' || line[1] < '0' || line[1] > '3' || line[2] != ' ')
            continue;
        line.resize(std::min(line.size(), line.find(';')));
        std::istringstream words(line);
        double             nx = x, ny = y, e = 0.;
        for (std::string word; words >> word;) {
            const double value = std::atof(word.c_str() + 1);
            switch (word.front()) {
            case 'X': nx = value; break;
            case 'Y': ny = value; break;
            case 'Z': z = value; break;
            case 'E': e = value; break;
            default: break;
            }
        }
        if (e > 0. && (nx != x || ny != y) && type.find(feature) != std::string::npos)
            out[int(std::lround(z * 100.))].emplace_back(Points{ Point::new_scale(x, y), Point::new_scale(nx, ny) });
        x = nx;
        y = ny;
    }
    return out;
}

// The length (mm) of support or raft printed inside a tower's outline on the same layer, over the copies' blocks.
double support_inside_towers(const std::string &gcode)
{
    double length = 0.;
    for (const std::string &block : blocks_of(gcode)) {
        std::map<int, Polylines> support = lines_of(block, "upport");
        for (const auto &[z, tower] : lines_of(block, "rime tower")) {
            Points points;
            for (const Polyline &line : tower)
                append(points, line.points);
            const Polygon outline = Geometry::convex_hull(points);
            if (outline.points.size() < 3)
                continue;
            for (const Polyline &line : intersection_pl(support[z], outline))
                length += unscale<double>(line.length());
        }
    }
    return length;
}

bool warned(const Print &print, const std::string &text)
{
    for (PrintStep step : { psWipeTower, psSkirtBrim })
        for (const PrintStateBase::Warning &w : print.step_state_with_warnings(step).warnings)
            if (w.current && w.message.find(text) != std::string::npos)
                return true;
    return false;
}

} // namespace

TEST_CASE("Object towers: a tower stands clear of its object's supports and raft", "[ObjectTowers]")
{
    using Items = std::vector<std::pair<std::string, std::string>>;
    const std::vector<std::pair<std::string, Items>> cases = {
        { "supports, no brim", { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "brim_type", "no_brim" }, { "support_expansion", "4" } } },
        { "supports, brim", { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_expansion", "8" } } },
        { "tree supports, no brim", { { "enable_support", "1" }, { "support_type", "tree(auto)" }, { "brim_type", "no_brim" } } },
        { "raft, no brim", { { "raft_layers", "3" }, { "brim_type", "no_brim" }, { "raft_first_layer_expansion", "5" } } },
    };
    for (const Machine *m : { &X1C, &U1, &CC })
        for (const auto &[name, items] : cases) {
            DYNAMIC_SECTION(m->printer << ", " << name)
            {
                DynamicPrintConfig cfg = machine_config(*m, true);
                for (const auto &[key, value] : items)
                    cfg.set_deserialize_strict(key, value);
                Print print;
                Model model;
                for (const double at : { -58., 58. }) {
                    const std::string object = "object" + std::to_string(int(at));
                    // The raft goes round what stands on the bed: a block, not the table's narrow foot.
                    if (cfg.opt_int("raft_layers") > 0)
                        add_two_colour_top(model, object, 0., m->bed_center + Vec2d(at, at));
                    else
                        add_table(model, object, m->bed_center + Vec2d(at, at));
                }
                process(print, model, cfg, *m);
                REQUIRE(print.object_wipe_towers().size() == 2);
                const std::string gcode = Test::gcode(print);
                CHECK_FALSE(lines_of(gcode, "upport").empty());
                CHECK_FALSE(lines_of(gcode, "rime tower").empty());
                CHECK(support_inside_towers(gcode) == 0.);
            }
        }
}

// Tree supports whose brim reaches farther than the settings tell before slicing: the tower is left out, and that is said.
TEST_CASE("Object towers: no tower where supports turn out to stand", "[ObjectTowers]")
{
    DynamicPrintConfig cfg = machine_config(U1, true);
    cfg.set_deserialize_strict({ { "enable_support", "1" }, { "support_type", "tree(auto)" }, { "support_style", "tree_slim" },
                                 { "tree_support_auto_brim", "0" }, { "tree_support_brim_width", "20" }, { "brim_type", "no_brim" } });
    Print print;
    Model model;
    add_table(model, "table0", U1.bed_center - Vec2d(58., 58.));
    add_table(model, "table1", U1.bed_center + Vec2d(58., 58.));
    process(print, model, cfg, U1);
    CHECK(print.object_wipe_towers().empty());
    CHECK(warned(print, "supports or a raft stand in its place"));
    CHECK(support_inside_towers(Test::gcode(print)) == 0.);
}

TEST_CASE("Object towers: arrange keeps the room for supports and raft too", "[ObjectTowers]")
{
    Model model;
    add_tall_cubes(model, X1C, 1);
    ModelObject       &object = *model.objects.front();
    DynamicPrintConfig cfg    = machine_config(X1C, true);
    cfg.set_deserialize_strict({ { "brim_type", "no_brim" }, { "enable_support", "0" }, { "support_type", "normal(auto)" },
                                 { "support_expansion", "4" }, { "raft_expansion", "1.5" }, { "raft_first_layer_expansion", "5" } });
    const auto unit_length = [&object](const DynamicPrintConfig &config) {
        ArrangePolygon ap = get_instance_arrange_poly(object.instances.front(), config);
        REQUIRE(reserve_object_prime_tower(ap, object, config));
        const Point size = get_extents(ap.poly.contour).size();
        return unscale<double>(std::max(size.x(), size.y()));
    };
    const double plain = unit_length(cfg);
    object.config.set_key_value("raft_layers", new ConfigOptionInt(2));
    CHECK(unit_length(cfg) == Approx(plain + 6.5).margin(0.01));
    object.config.erase("raft_layers");
    object.config.set_key_value("enable_support", new ConfigOptionBool(true));
    CHECK(unit_length(cfg) == Approx(plain + 11.).margin(0.01));
}

TEST_CASE("Object towers: the skirt round a tower stays on the plate", "[ObjectTowers]")
{
    for (const Machine *m : { &X1C, &U1, &CC })
        for (const bool per_object : { false, true })
            for (const char *min_length : { "0", "30" }) {
                DYNAMIC_SECTION(m->printer << (per_object ? ", skirt per object" : ", combined skirt") << ", at least " << min_length << " mm of filament")
                {
                    DynamicPrintConfig cfg = machine_config(*m, true);
                    cfg.set_deserialize_strict({ { "skirt_type", per_object ? "perobject" : "combined" }, { "skirt_loops", per_object ? "1" : "2" },
                                                 { "skirt_distance", per_object ? "9" : "2" }, { "skirt_height", "1" },
                                                 { "min_skirt_length", per_object ? "0" : min_length } });
                    // The first copy near the left edge: its own skirt stays on the plate, one round a tower behind it would not.
                    Print print;
                    Model model;
                    for (const double x : { per_object ? 25. : 17., 200. }) {
                        ModelObject *object = add_cube(model, "cube" + std::to_string(int(x)), 2, Vec3f(1.f, 1.f, 0.25f));
                        place(object, Vec2d(x, m->bed_center.y()));
                    }
                    process(print, model, cfg, *m);
                    CHECK(print.object_wipe_towers().size() == 2);
                    const BoundingBoxf bed(print.config().printable_area.values);
                    size_t             loops = 0;
                    BoundingBoxf       laid;
                    for (const auto &[z, lines] : lines_of(Test::gcode(print), "kirt"))
                        for (const Polyline &line : lines) {
                            ++loops;
                            for (const Point &point : line.points)
                                laid.merge(unscale(point));
                        }
                    REQUIRE(loops > 0);
                    CHECK(laid.min.x() >= bed.min.x());
                    CHECK(laid.min.y() >= bed.min.y());
                    CHECK(laid.max.x() <= bed.max.x());
                    CHECK(laid.max.y() <= bed.max.y());
                }
            }
}

TEST_CASE("Object towers: no tower where its skirt would leave the plate, and that is said", "[ObjectTowers]")
{
    DynamicPrintConfig cfg = machine_config(U1, true);
    cfg.set_deserialize_strict({ { "skirt_type", "combined" }, { "skirt_loops", "1" }, { "skirt_height", "1" }, { "skirt_distance", "110" } });
    Print print;
    Model model;
    add_row(model, U1, { 2, 2 }, 40.);
    std::vector<StringObjectException> warnings;
    REQUIRE(apply_validate(print, model, cfg, U1, &warnings).string.empty());
    CHECK(print.plan_object_towers().towers.size() == 2);
    for (const ObjectTowerPlacement &tower : print.plan_object_towers().towers)
        CHECK_FALSE(tower.placed);
    CHECK(std::count_if(warnings.begin(), warnings.end(), [](const StringObjectException &w) {
              return w.string.find("the skirt around the tower would leave the plate") != std::string::npos;
          }) == 2);
}

TEST_CASE("Object towers: the path conflict check knows them", "[ObjectTowers]")
{
    for (const Machine *m : { &X1C, &U1, &CC, &Voron }) {
        DYNAMIC_SECTION(m->printer)
        {
            Print print;
            Model model;
            add_row(model, *m, { 2, 2 }, 110.);
            process(print, model, machine_config(*m, true), *m);
            const std::vector<ConflictTower> towers = print.conflict_towers();
            REQUIRE(towers.size() == 2);
            // Nothing to report on a plate that is right.
            CHECK_FALSE(print.get_conflict_result().has_value());
            const PrintObjectPtrs objects = print.objects_mutable();
            CHECK_FALSE(ConflictChecker::find_inter_of_lines_in_diff_objs(objects, towers).has_value());

            // The second tower on its own copy, on the other copy, and on the other tower.
            const auto reported = [&](const Vec2d &pos) {
                FakeWipeTower moved = *towers[1].walls;
                moved.set_pos(pos.cast<float>());
                return ConflictChecker::find_inter_of_lines_in_diff_objs(objects, { towers[0], { &moved, towers[1].instance } });
            };
            for (const ConflictTower &copy : towers) {
                const Vec3d             centre   = copy.instance->model_instance->get_offset();
                const ConflictResultOpt conflict = reported(Vec2d(centre.x() - 5., centre.y() - 5.));
                REQUIRE(conflict.has_value());
                CHECK(conflict->_objName1 == "WipeTower");
                CHECK(conflict->_obj1 == nullptr);
                CHECK(conflict->_obj2 == copy.instance);
                CHECK(conflict->_objName2 == copy.instance->model_instance->get_object()->name);
            }
            const ConflictResultOpt conflict = reported(towers[0].walls->pos.cast<double>() + Vec2d(3., 3.));
            REQUIRE(conflict.has_value());
            CHECK(conflict->_objName1 == "WipeTower");
            CHECK(conflict->_obj2 != nullptr);
        }
    }
}
