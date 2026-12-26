#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtruderAreas.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/SupportFilament.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;

// The filament of support on the dual-nozzle printers, whose nozzles each miss a strip of the bed (H2D: the left nozzle
// reaches X 0..325, the right one X 25..350). tests/recipes_h2d_grouping_faults.md, 2a.
// Filaments are 0-based in what the tests read and 1-based in the settings; nozzles: 1 = left, 2 = right.

namespace {

struct Machine
{
    std::string name, printer, process, filament;
    double      right_from; // where the right nozzle's reach starts
    int         tower_y = 250;
};

const Machine H2D{ "H2D", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", 25. };
const Machine H2D_PRO{ "H2D Pro", "Bambu Lab H2D Pro 0.4 nozzle", "0.20mm Standard @BBL H2DP", "Bambu PLA Basic @BBL H2DP", 25. };
const Machine H2C{ "H2C", "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C", 25. };
const Machine X2D{ "X2D", "Bambu Lab X2D 0.4 nozzle", "0.20mm Standard @BBL X2D", "Bambu PLA Basic @BBL X2D 0.4 nozzle", 20.5, 190 };

PresetBundle &bbl_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("supreach_%%%%-%%%%");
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

using Settings = std::vector<std::pair<std::string, std::string>>;

// `map`: a manual filament map, or empty for the automatic one.
DynamicPrintConfig machine_config(const Machine &machine, size_t filaments, const std::string &map, const Settings &settings = {})
{
    PresetBundle &b = bbl_bundle();
    REQUIRE(b.printers.select_preset_by_name(machine.printer, true));
    REQUIRE(b.prints.select_preset_by_name(machine.process, true));
    REQUIRE(b.filaments.select_preset_by_name(machine.filament, true));
    b.filament_presets = { machine.filament };
    const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, machine.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    std::string        flush;
    for (size_t from = 0; from < filaments; ++from)
        for (size_t to = 0; to < filaments; ++to)
            flush += (flush.empty() ? "" : ",") + std::string(from == to ? "0" : "200");
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. },
                                 { "wipe_tower_y", machine.tower_y },
                                 { "flush_volumes_matrix", flush },
                                 { "flush_multiplier", "1" },
                                 { "brim_type", "no_brim" },
                                 { "skirt_loops", 0 },
                                 { "enable_support", 1 },
                                 { "support_type", "normal(auto)" },
                                 { "support_threshold_angle", 30 },
                                 { "support_filament", 0 },
                                 { "support_interface_filament", 0 } });
    if (!map.empty())
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", map } });
    for (const auto &[key, value] : settings)
        cfg.set_deserialize_strict(key, value);
    return cfg;
}

TriangleMesh box(double x, double y, double z, double sx, double sy, double sz)
{
    TriangleMesh mesh = make_cube(sx, sy, sz);
    mesh.translate(float(x), float(y), float(z));
    return mesh;
}

// The parts keep their place: a box's corner is where the test puts it on the plate.
ModelObject *add_object(Model &model, const std::string &name, const std::vector<std::pair<TriangleMesh, int>> &parts)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    for (const auto &[mesh, filament] : parts)
        object->add_volume(mesh)->config.set("extruder", filament);
    object->config.set("extruder", parts.front().second);
    object->add_instance();
    return object;
}

// 2a: a post with a roof over the left strip (filament 1) and a block (filament 2) on the same layers.
void post_and_block(Model &model, double x = 4.)
{
    TriangleMesh post = box(x, 150, 0, 6, 16, 5);
    post.merge(box(x + 4, 150, 4, 16, 16, 1));
    add_object(model, "post", { { post, 1 } });
    add_object(model, "block", { { box(100, 150, 0, 16, 16, 5), 2 } });
}

// One object: a leg of filament 2 and on it a roof of filament 1, so the layers under the roof have filament 2 only.
// IN_STRIP: the roof itself is out in the left strip. A manual map refuses that before slicing, because one filament of the
// object is on the right nozzle; there the roof ends short of the strip (BESIDE_STRIP) and its support SPREADs into it.
constexpr double IN_STRIP     = 4.;
constexpr double BESIDE_STRIP = 26.;
const Settings   SPREAD{ { "support_expansion", "4" } };
ModelObject     *roof_on_leg(Model &model, double x, int leg = 2, int roof = 1)
{
    return add_object(model, "table", { { box(x + 24, 150, 0, 16, 16, 4), leg }, { box(x, 150, 4, 40, 16, 1), roof } });
}

Settings operator+(Settings a, const Settings &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

struct Sliced
{
    Print                                 print;
    Model                                 model;
    std::shared_ptr<GCodeProcessorResult> result = std::make_shared<GCodeProcessorResult>();
    std::string                           gcode;

    void apply(const DynamicPrintConfig &cfg)
    {
        print.is_BBL_printer() = true;
        print.set_status_silent();
        print.apply(model, cfg);
        REQUIRE(print.validate().string.empty());
    }
    void export_gcode()
    {
        print.process();
        const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("supreach_%%%%-%%%%.gcode");
        print.export_gcode(path.string(), result.get(), nullptr);
        {
            boost::nowide::ifstream in(path.string(), std::ios::binary);
            gcode.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
    }
    // 1-based nozzle of every filament, as the printer is told.
    std::vector<int> map() const { return print.config().filament_map.values; }
};

struct Lines
{
    double min_x = 1e9, max_x = -1e9, length = 0.;
    int    moves = 0;
};

enum class Part { Base, Interface, Support };

bool is_part(ExtrusionRole role, Part part)
{
    const bool interface_role = role == erSupportMaterialInterface;
    const bool base_role      = role == erSupportMaterial || role == erSupportTransition;
    return part == Part::Base ? base_role : part == Part::Interface ? interface_role : base_role || interface_role;
}

// The support lines of the G-code by filament.
std::map<int, Lines> support_lines(const Sliced &s, Part part = Part::Support)
{
    std::map<int, Lines> out;
    Vec3f                start = Vec3f::Zero();
    for (const GCodeProcessorResult::MoveVertex &move : s.result->moves) {
        if (move.actual_speed_point || move.type == EMoveType::Seam)
            continue;
        if (move.type == EMoveType::Extrude && !move.prepare_stage && is_part(move.extrusion_role, part)) {
            Lines &lines = out[int(move.extruder_id)];
            for (float x : { start.x(), move.position.x() }) {
                lines.min_x = std::min(lines.min_x, double(x));
                lines.max_x = std::max(lines.max_x, double(x));
            }
            lines.length += (move.position - start).head<2>().norm();
            ++lines.moves;
        }
        start = move.position;
    }
    return out;
}

// All the support that was sliced is in the G-code: a filament that is not scheduled on a layer would drop it.
void check_all_support_printed(const Sliced &s)
{
    std::function<double(const ExtrusionEntityCollection &)> length = [&length](const ExtrusionEntityCollection &fills) {
        double sum = 0.;
        for (const ExtrusionEntity *entity : fills.entities)
            sum += entity->is_collection() ? length(static_cast<const ExtrusionEntityCollection &>(*entity)) :
                                             entity->role() == erIroning ? 0. : unscale<double>(entity->length());
        return sum;
    };
    double planned = 0.;
    for (const PrintObject *object : s.print.objects())
        for (const SupportLayer *layer : object->support_layers())
            planned += double(object->instances().size()) * length(layer->support_fills);
    double printed = 0.;
    for (const auto &[filament, lines] : support_lines(s))
        printed += lines.length;
    REQUIRE(planned > 100.);
    CHECK_THAT(printed, Catch::Matchers::WithinRel(planned, 0.02));
}

// Every nozzle stays where it reaches while it lays support.
void check_support_reached(const Sliced &s, const Machine &machine = H2D)
{
    const std::vector<int> map  = s.map();
    const double           left = unscale<double>(get_extents(s.print.get_extruder_areas().printable.front()).max.x());
    for (const auto &[filament, lines] : support_lines(s)) {
        CAPTURE(filament, map[size_t(filament)], lines.min_x, lines.max_x, lines.moves);
        if (map[size_t(filament)] == 2)
            CHECK(lines.min_x >= machine.right_from - 0.1);
        else
            CHECK(lines.max_x <= left + 0.1);
    }
    check_all_support_printed(s);
}

std::set<int> filaments_of(const std::map<int, Lines> &lines)
{
    std::set<int> out;
    for (const auto &[filament, l] : lines)
        out.insert(filament);
    return out;
}

// The prime tower was planned, and its wipe volumes with it, for the very tool changes the G-code makes.
void check_tower_matches(const Sliced &s)
{
    std::vector<int> planned;
    for (const auto &layer : s.print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &change : layer)
            if (change.is_tool_change && !change.combined_away && change.initial_tool != change.new_tool) {
                if (planned.empty())
                    planned.push_back(int(change.initial_tool));
                planned.push_back(int(change.new_tool));
            }
    std::vector<int> printed;
    for (const GCodeProcessorResult::MoveVertex &move : s.result->moves)
        if (move.type == EMoveType::Extrude && !move.prepare_stage && move.extrusion_role != erCustom &&
            (printed.empty() || int(move.extruder_id) != printed.back()))
            printed.push_back(int(move.extruder_id));
    REQUIRE(planned.size() > 1);
    CHECK(printed == planned);
}

// Everything the G-code prints but the tower and the purge line, by filament.
std::map<int, Lines> part_lines(const Sliced &s)
{
    std::map<int, Lines> out;
    Vec3f                start = Vec3f::Zero();
    for (const GCodeProcessorResult::MoveVertex &move : s.result->moves) {
        if (move.actual_speed_point || move.type == EMoveType::Seam)
            continue;
        if (move.type == EMoveType::Extrude && !move.prepare_stage && move.extrusion_role != erCustom && move.extrusion_role != erWipeTower &&
            move.extrusion_role != erNone) {
            Lines &lines = out[int(move.extruder_id)];
            for (float x : { start.x(), move.position.x() }) {
                lines.min_x = std::min(lines.min_x, double(x));
                lines.max_x = std::max(lines.max_x, double(x));
            }
            lines.length += (move.position - start).head<2>().norm();
            ++lines.moves;
        }
        start = move.position;
    }
    return out;
}

// H2D: every nozzle stays where it reaches while it prints anything of the parts.
void check_parts_reached(const Sliced &s)
{
    const std::vector<int> map = s.map();
    for (const auto &[filament, lines] : part_lines(s)) {
        CAPTURE(filament, map[size_t(filament)], lines.min_x, lines.max_x, lines.moves);
        if (map[size_t(filament)] == 2)
            CHECK(lines.min_x >= H2D.right_from - 0.1);
        else
            CHECK(lines.max_x <= 325.1);
    }
}

double total_length(const std::map<int, Lines> &lines)
{
    double sum = 0.;
    for (const auto &[filament, l] : lines)
        sum += l.length;
    return sum;
}

double tower_purge(const Sliced &s)
{
    double sum = 0.;
    for (const auto &layer : s.print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &change : layer)
            sum += change.purge_volume;
    return sum;
}

void set_mixed(DynamicPrintConfig &cfg, int a, int b)
{
    MixedFilamentManager mgr;
    mgr.add_custom_filament(unsigned(a), unsigned(b), 50, { "#E01919", "#1943E0", "#19E043" });
    cfg.set_key_value("mixed_filament_definitions", new ConfigOptionString(mgr.serialize_custom_entries()));
}

} // namespace

TEST_CASE("Free support in one nozzle's strip is printed by the filament on that nozzle", "[SupportReach][ToolOrdering][GCode]")
{
    const Machine     machine = GENERATE(H2D, H2D_PRO, H2C, X2D);
    const std::string map     = GENERATE(std::string(), std::string("1,2"));
    const std::string type    = GENERATE(std::string("normal(auto)"), std::string("tree(auto)"));
    DYNAMIC_SECTION(machine.name << (map.empty() ? ", automatic map, " : ", manual map, ") << type)
    {
        Sliced s;
        post_and_block(s.model);
        s.apply(machine_config(machine, 2, map, { { "support_type", type } }));
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 1, 2 });
        const auto lines = support_lines(s);
        REQUIRE(lines.count(0) == 1);
        CHECK(lines.at(0).min_x < machine.right_from - 10.); // it is in the strip
        CHECK(filaments_of(lines) == std::set<int>{ 0 });
        check_support_reached(s, machine);
        check_tower_matches(s);
    }
}

TEST_CASE("Free support both nozzles reach keeps the filament the layer starts with", "[SupportReach][ToolOrdering][GCode]")
{
    const std::string map = GENERATE(std::string(), std::string("1,2"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Sliced s;
        post_and_block(s.model, 64.);
        s.apply(machine_config(H2D, 2, map));
        s.export_gcode();
        CHECK(filaments_of(support_lines(s)) == std::set<int>{ 0, 1 });
        check_support_reached(s);
        check_tower_matches(s);
    }
}

TEST_CASE("The object's own filament is added where no filament of the layer reaches its support", "[SupportReach][ToolOrdering][GCode]")
{
    // Only normal support spreads (support_expansion), so no tree on the manual map.
    const int  plate     = GENERATE(0, 1, 2);
    const bool automatic = plate < 2;
    const bool tower     = GENERATE(true, false);
    const std::string type = plate == 1 ? "tree(auto)" : "normal(auto)";
    DYNAMIC_SECTION((automatic ? "automatic map, " : "manual map, ") << type << (tower ? ", prime tower" : ", no prime tower"))
    {
        Sliced s;
        roof_on_leg(s.model, automatic ? IN_STRIP : BESIDE_STRIP);
        s.apply(machine_config(H2D, 2, automatic ? "" : "1,2",
                               Settings{ { "support_type", type }, { "enable_prime_tower", tower ? "1" : "0" } } + (automatic ? Settings{} : SPREAD)));
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 1, 2 });
        const auto lines = support_lines(s);
        REQUIRE(lines.count(0) == 1);
        CHECK(lines.at(0).min_x < 24.);
        check_support_reached(s);
        if (tower)
            check_tower_matches(s);
    }
}

TEST_CASE("A raft in one nozzle's strip is printed by the filament on that nozzle", "[SupportReach][ToolOrdering][GCode]")
{
    const std::string map = GENERATE(std::string(), std::string("1,2"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Sliced s;
        // The raft is wider than the object: it stays on the bed.
        roof_on_leg(s.model, map.empty() ? 12. : BESIDE_STRIP);
        s.apply(machine_config(H2D, 2, map, SPREAD + Settings{ { "raft_layers", "3" } }));
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 1, 2 });
        CHECK(support_lines(s).at(0).min_x < 24.);
        check_support_reached(s);
        check_tower_matches(s);

        // The raft's layers took filament 2 from the object above. Where filament 1 prints them it is the only one loaded.
        int                 raft_only = 0;
        const ToolOrdering &ordering  = s.print.get_tool_ordering();
        const SupportReach  reach(s.print);
        const PrintObject  &table = *s.print.objects().front();
        for (const SupportLayer *layer : table.support_layers()) {
            const LayerTools &lt = ordering.tools_for_layer(layer->print_z);
            if (layer == table.support_layers().front() || lt.has_object || layer->support_fills.entities.empty() ||
                reach.reaches(1, table, *layer, true, true))
                continue;
            CAPTURE(layer->print_z);
            ++raft_only;
            CHECK(lt.extruders == std::vector<unsigned int>{ 0 });
        }
        CHECK(raft_only > 0);
    }
}

TEST_CASE("Print by object: free support stays in reach", "[SupportReach][ToolOrdering][GCode]")
{
    const bool automatic = GENERATE(true, false);
    DYNAMIC_SECTION("two objects, " << (automatic ? "the plate's map" : "manual map"))
    {
        Sliced s;
        roof_on_leg(s.model, BESIDE_STRIP);
        add_object(s.model, "block", { { box(200, 150, 0, 16, 16, 5), 2 } });
        DynamicPrintConfig cfg = machine_config(H2D, 2, automatic ? "" : "1,2", SPREAD + Settings{ { "print_sequence", "by object" } });
        cfg.set_deserialize_strict({ { "filament_map", "1,2" } });
        s.apply(cfg);
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 1, 2 });
        CHECK(support_lines(s).at(0).min_x < 24.);
        check_support_reached(s);
    }
}

TEST_CASE("Print by object, one object with a prime tower: the export follows the map grouped with the tower", "[SupportReach][ToolOrdering][GCode]")
{
    Sliced s;
    // Only the left nozzle reaches the roof, so the grouping turns this map round after the objects were planned with it.
    roof_on_leg(s.model, IN_STRIP);
    DynamicPrintConfig cfg = machine_config(H2D, 2, "", { { "print_sequence", "by object" } });
    cfg.set_deserialize_strict({ { "filament_map", "2,1" } });
    s.apply(cfg);
    s.export_gcode();
    REQUIRE(s.map() == std::vector<int>{ 1, 2 });
    CHECK(support_lines(s).at(0).min_x < 24.);
    check_support_reached(s);
    check_tower_matches(s);
}

TEST_CASE("The automatic map puts a support filament on a nozzle that reaches its support", "[SupportReach][ToolOrdering][GCode]")
{
    // Filament 3 is cheap to flush with filament 2 only, so without the support's reach the two share the right nozzle.
    const Settings fixed = GENERATE(Settings{ { "support_filament", "3" }, { "support_interface_filament", "3" } },
                                    Settings{ { "support_interface_filament", "3" } }, Settings{ { "support_filament", "3" } });
    const bool     strip = GENERATE(true, false);
    DYNAMIC_SECTION(fixed.front().first << " of " << fixed.size() << (strip ? ", in the strip" : ", reached by both"))
    {
        Sliced s;
        post_and_block(s.model, strip ? 4. : 64.);
        DynamicPrintConfig cfg = machine_config(H2D, 3, "", fixed);
        cfg.set_deserialize_strict({ { "flush_volumes_matrix", "0,800,800,800,0,10,800,10,0" } });
        s.apply(cfg);
        s.export_gcode();
        const std::vector<int> map = s.map();
        CAPTURE(map);
        CHECK(support_lines(s).count(2) == 1);
        if (strip) {
            CHECK(map == std::vector<int>{ 1, 2, 1 });
            check_support_reached(s);
        } else
            CHECK(map[1] == map[2]);
        check_all_support_printed(s);
    }
}

TEST_CASE("Support out of reach does not cancel the limit its filament's walls set", "[SupportReach][ToolOrdering]")
{
    // Filament 1 prints walls in the left strip and, as its support filament, support in the right one: no nozzle does both.
    Sliced s;
    add_object(s.model, "left_block", { { box(4, 150, 0, 16, 16, 5), 1 } });
    TriangleMesh post = box(340, 150, 0, 6, 16, 5);
    post.merge(box(326, 150, 4, 16, 16, 1));
    add_object(s.model, "right_post", { { post, 2 } });
    s.apply(machine_config(H2D, 2, "", { { "support_filament", "1" }, { "support_interface_filament", "1" } }));
    s.print.process();
    const std::vector<std::set<int>> &barred = s.print.get_geometric_unprintable_filaments();
    REQUIRE(barred.size() == 2);
    CHECK(barred[0] == std::set<int>{ 1 });
    CHECK(barred[1] == std::set<int>{ 0 });
    CHECK(s.map() == std::vector<int>{ 1, 2 });
}

TEST_CASE("A manual map is kept when a support filament is out of reach", "[SupportReach][ToolOrdering][GCode]")
{
    Sliced s;
    post_and_block(s.model);
    s.apply(machine_config(H2D, 3, "1,2,2", { { "support_filament", "3" }, { "support_interface_filament", "3" } }));
    s.print.process();
    CHECK(s.map() == std::vector<int>{ 1, 2, 2 });
    const PrintObject &post = *s.print.objects().front();
    const SupportReach reach(s.print);
    int                out_of_reach = 0;
    for (const SupportLayer *layer : post.support_layers())
        if (!layer->support_fills.entities.empty()) {
            const LayerTools      &tools  = s.print.get_tool_ordering().tools_for_layer(layer->print_z);
            const SupportFilaments chosen = support_layer_filaments(s.print, post, *layer, tools, tools.extruders, reach);
            CHECK(chosen.base_filament == 2);
            CHECK(chosen.interface_filament == 2);
            CHECK(tools.has_extruder(2));
            out_of_reach += reach.reaches(2, post, *layer, true, true) ? 0 : 1;
        }
    CHECK(out_of_reach > 0);
}

TEST_CASE("The base avoids the interface filament when its own filament reaches it", "[SupportReach][ToolOrdering][GCode]")
{
    Sliced s;
    roof_on_leg(s.model, BESIDE_STRIP);
    s.apply(machine_config(H2D, 3, "1,2,1", SPREAD + Settings{ { "support_interface_filament", "3" } }));
    s.export_gcode();
    const auto base = support_lines(s, Part::Base);
    CHECK(base.count(2) == 0);
    CHECK(base.count(0) == 1);
    CHECK(filaments_of(support_lines(s, Part::Interface)) == std::set<int>{ 2 });
    check_support_reached(s);
    check_tower_matches(s);
}

TEST_CASE("Flush into support takes only support the new filament's nozzle reaches", "[SupportReach][WipeTower][GCode]")
{
    // Filaments 2 and 3 share the right nozzle, so every layer with both flushes.
    const bool strip = GENERATE(true, false);
    DYNAMIC_SECTION((strip ? "support in the left strip" : "support both nozzles reach"))
    {
        double purge[2];
        for (int into_support : { 0, 1 }) {
            Sliced s;
            post_and_block(s.model, strip ? 4. : 64.);
            add_object(s.model, "block3", { { box(140, 150, 0, 16, 16, 5), 3 } });
            s.apply(machine_config(H2D, 3, "1,2,2", { { "flush_into_support", std::to_string(into_support) } }));
            s.export_gcode();
            purge[into_support] = tower_purge(s);
            if (strip) {
                CHECK(filaments_of(support_lines(s)) == std::set<int>{ 0 });
                check_support_reached(s);
            }
            check_all_support_printed(s);
            check_tower_matches(s);
        }
        CAPTURE(purge[0], purge[1]);
        if (strip)
            CHECK_THAT(purge[1], Catch::Matchers::WithinRel(purge[0], 0.001));
        else
            CHECK(purge[1] < purge[0]);
    }
}

TEST_CASE("Free support of an object with a mixed filament stays in reach", "[SupportReach][MixedFilament][GCode]")
{
    // Slot 4 alternates filaments 1 and 3, both on the left nozzle.
    const bool leg = GENERATE(false, true);
    DYNAMIC_SECTION((leg ? "added on layers without it" : "on its own layers"))
    {
        Sliced s;
        if (leg)
            roof_on_leg(s.model, BESIDE_STRIP, 2, 4);
        else {
            TriangleMesh post = box(4, 150, 0, 6, 16, 5);
            post.merge(box(8, 150, 4, 16, 16, 1));
            add_object(s.model, "post", { { post, 4 } });
            add_object(s.model, "block", { { box(100, 150, 0, 16, 16, 5), 2 } });
        }
        DynamicPrintConfig cfg = machine_config(H2D, 3, "1,2,1", leg ? SPREAD : Settings{});
        set_mixed(cfg, 1, 3);
        s.apply(cfg);
        s.export_gcode();
        const auto lines = support_lines(s);
        CHECK(lines.count(0) + lines.count(2) >= 1);
        check_support_reached(s);
        check_tower_matches(s);
    }
}

TEST_CASE("Copies and objects of the same shape: every one's support is reached", "[SupportReach][ToolOrdering][GCode]")
{
    const bool instances = GENERATE(true, false);
    DYNAMIC_SECTION((instances ? "copies of one object" : "two objects that share their layers"))
    {
        Sliced s;
        // The one both nozzles reach comes first.
        ModelObject *middle = roof_on_leg(s.model, BESIDE_STRIP);
        middle->instances.front()->set_offset(Vec3d(100., 0., 0.));
        if (instances)
            middle->add_instance(Vec3d(0., 0., 0.), Vec3d::Ones(), Vec3d::Zero(), Vec3d::Ones());
        else
            roof_on_leg(s.model, BESIDE_STRIP);
        s.apply(machine_config(H2D, 2, "1,2", SPREAD));
        s.export_gcode();
        CHECK(support_lines(s).at(0).min_x < 24.);
        check_support_reached(s);
        check_tower_matches(s);
    }
}

TEST_CASE("Moving an object into the strip plans its support again", "[SupportReach][ToolOrdering][Print]")
{
    const std::string map = GENERATE(std::string(), std::string("1,2"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Sliced                   s;
        const DynamicPrintConfig cfg   = machine_config(H2D, 2, map, map.empty() ? Settings{} : SPREAD);
        ModelObject             *table = roof_on_leg(s.model, map.empty() ? IN_STRIP : BESIDE_STRIP);
        table->instances.front()->set_offset(Vec3d(60., 0., 0.));
        s.apply(cfg);
        s.export_gcode();
        CHECK(filaments_of(support_lines(s)).count(1) == 1);

        table->instances.front()->set_offset(Vec3d(0., 0., 0.));
        s.result = std::make_shared<GCodeProcessorResult>();
        s.apply(cfg);
        s.export_gcode();
        REQUIRE(support_lines(s).count(0) == 1);
        CHECK(support_lines(s).at(0).min_x < 24.);
        check_support_reached(s);
        check_tower_matches(s);
    }
}

TEST_CASE("An automatic map is made again for free support its filaments' nozzle does not reach", "[SupportReach][ToolOrdering][GCode]")
{
    // The grouping puts a lone filament on the right nozzle. The part is in reach of both, what holds it up is not.
    for (const Machine &machine : { H2D, H2D_PRO, H2C, X2D })
        DYNAMIC_SECTION(machine.name << ", support")
        {
            Sliced s;
            roof_on_leg(s.model, machine.right_from + 1., 1, 1);
            s.apply(machine_config(machine, 1, "", SPREAD));
            s.export_gcode();
            CHECK(s.map() == std::vector<int>{ 1 });
            CHECK(support_lines(s).at(0).min_x < machine.right_from - 0.5);
            check_support_reached(s, machine);
        }
    const std::string type = GENERATE(std::string("normal(auto)"), std::string("tree(auto)"));
    DYNAMIC_SECTION("H2D, raft, " << type)
    {
        Sliced s;
        add_object(s.model, "on_raft", { { box(28, 150, 0, 20, 20, 5), 1 } });
        add_object(s.model, "block", { { box(120, 150, 0, 20, 20, 5), 2 } });
        s.apply(machine_config(H2D, 2, "", { { "support_type", type }, { "raft_layers", "2" }, { "raft_expansion", "6" } }));
        s.export_gcode();
        CHECK(support_lines(s).at(0).min_x < 24.5);
        check_support_reached(s);
        check_tower_matches(s);
    }
    SECTION("H2D, reached by both: the map stays")
    {
        Sliced s;
        roof_on_leg(s.model, 60., 1, 1);
        s.apply(machine_config(H2D, 1, "", SPREAD));
        s.export_gcode();
        CHECK(s.map() == std::vector<int>{ 2 });
    }
}

TEST_CASE("Regrouping for support: walls before support, support before brims", "[SupportReach][BrimSkirtReach][ToolOrdering][GCode]")
{
    auto with_brim = [](ModelObject *object) {
        object->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
        object->config.set_key_value("brim_width", new ConfigOptionFloat(8.));
    };
    Sliced s;
    roof_on_leg(s.model, BESIDE_STRIP, 1, 1); // its support asks for the left nozzle
    SECTION("walls in the right strip")
    {
        add_object(s.model, "right_block", { { box(330, 150, 0, 16, 16, 5), 1 } });
        s.apply(machine_config(H2D, 1, "", SPREAD));
        // Not exported: no nozzle does both, so the support stays out of reach.
        s.print.process();
        CHECK(s.map() == std::vector<int>{ 2 });
    }
    SECTION("walls in the right strip, and filament 1 on the left nozzle would save flushes")
    {
        add_object(s.model, "right_block", { { box(330, 150, 0, 16, 16, 5), 1 } });
        add_object(s.model, "second_right_block", { { box(330, 100, 0, 16, 16, 5), 2 } });
        s.apply(machine_config(H2D, 2, "", SPREAD));
        s.print.process();
        CHECK(s.map() == std::vector<int>{ 2, 2 });
    }
    SECTION("the same filament's brim in the right strip")
    {
        with_brim(add_object(s.model, "right_block", { { box(306, 150, 0, 16, 16, 5), 1 } }));
        s.apply(machine_config(H2D, 1, "", SPREAD));
        s.export_gcode();
        CHECK(s.map() == std::vector<int>{ 1 });
        check_support_reached(s);
        check_parts_reached(s);
    }
    SECTION("another filament's brim in the right strip")
    {
        // Too low for filament 2 to be on the layers of the support above.
        with_brim(add_object(s.model, "right_block", { { box(306, 150, 0, 16, 16, 1), 2 } }));
        s.apply(machine_config(H2D, 2, "", SPREAD));
        s.export_gcode();
        CHECK(s.map() == std::vector<int>{ 1, 2 });
        CHECK(part_lines(s).at(1).max_x > 328.);
        check_support_reached(s);
        check_parts_reached(s);
        check_tower_matches(s);
    }
}

TEST_CASE("Free support its object's filaments cannot reach takes another filament of the print", "[SupportReach][ToolOrdering][GCode]")
{
    const bool raft = GENERATE(false, true);
    const bool automatic = GENERATE(false, true);
    DYNAMIC_SECTION((raft ? "raft, " : "support, ") << (automatic ? "automatic map" : "manual map"))
    {
        Sliced s;
        if (raft)
            add_object(s.model, "on_raft", { { box(28, 150, 0, 20, 20, 5), 1 } });
        else
            roof_on_leg(s.model, BESIDE_STRIP, 1, 1);
        // So low that filament 2 is not on the layers above.
        add_object(s.model, "block", { { box(120, 150, 0, 16, 16, 1), 2 } });
        // Walls that keep filament 1 off the left nozzle, on an automatic map too.
        if (automatic)
            add_object(s.model, "right_block", { { box(328, 150, 0, 8, 16, 5), 1 } });
        s.apply(machine_config(H2D, 2, automatic ? "" : "2,1",
                               raft ? Settings{ { "raft_layers", "2" }, { "raft_expansion", "6" } } : SPREAD));
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 2, 1 });
        CHECK(support_lines(s).at(1).min_x < 24.5);
        check_support_reached(s);
        check_tower_matches(s);
    }
    SECTION("print by object: a filament of the other object")
    {
        Sliced s;
        roof_on_leg(s.model, BESIDE_STRIP, 1, 1);
        add_object(s.model, "block", { { box(200, 150, 0, 16, 16, 5), 2 } });
        s.apply(machine_config(H2D, 2, "2,1", SPREAD + Settings{ { "print_sequence", "by object" } }));
        s.export_gcode();
        REQUIRE(s.map() == std::vector<int>{ 2, 1 });
        check_support_reached(s);
    }
}

TEST_CASE("Free support is not given another object's soluble filament", "[SupportReach][ToolOrdering][GCode]")
{
    // Filament 2 is soluble and on the left nozzle; filament 3 is not, on either.
    const bool left = GENERATE(true, false);
    DYNAMIC_SECTION("filament 3 on the " << (left ? "left" : "right") << " nozzle")
    {
        Sliced s;
        roof_on_leg(s.model, BESIDE_STRIP, 1, 1);
        add_object(s.model, "soluble", { { box(120, 150, 0, 16, 16, 1), 2 } });
        add_object(s.model, "block", { { box(160, 150, 0, 16, 16, 1), 3 } });
        s.apply(machine_config(H2D, 3, left ? "2,1,1" : "2,1,2", SPREAD + Settings{ { "filament_soluble", "0,1,0" } }));
        // Exported only where the support is in reach.
        if (left)
            s.export_gcode();
        else
            s.print.process();
        // Above the blocks.
        std::set<unsigned int> on_layers;
        for (const LayerTools &lt : s.print.get_tool_ordering())
            if (lt.print_z > 1.5)
                on_layers.insert(lt.extruders.begin(), lt.extruders.end());
        CHECK(on_layers == (left ? std::set<unsigned int>{ 0, 2 } : std::set<unsigned int>{ 0 }));
        if (left) {
            check_support_reached(s);
            check_tower_matches(s);
        }
    }
}

TEST_CASE("Flush into infill and objects takes only parts the new filament's nozzle reaches", "[SupportReach][WipeTower][GCode]")
{
    // Filaments 2 and 3 share the right nozzle, so every layer flushes. Only the first object takes flushes.
    enum class Place { Strip, Middle, Both };
    const std::string flush = GENERATE(std::string("flush_into_infill"), std::string("flush_into_objects"));
    const Place       place = GENERATE(Place::Strip, Place::Middle, Place::Both);
    DYNAMIC_SECTION(flush << (place == Place::Strip ? ", in the left strip" : place == Place::Middle ? ", in the middle" : ", a copy in each"))
    {
        double purge[2], length[2];
        for (const bool on : { false, true }) {
            Sliced       s;
            ModelObject *taker = add_object(s.model, "taker", { { box(4, 150, 0, 20, 20, 5), 1 } });
            taker->config.set_key_value(flush, new ConfigOptionBool(on));
            if (place == Place::Middle)
                taker->instances.front()->set_offset(Vec3d(60., 0., 0.));
            if (place == Place::Both)
                taker->add_instance(Vec3d(60., 0., 0.), Vec3d::Ones(), Vec3d::Zero(), Vec3d::Ones());
            add_object(s.model, "block2", { { box(120, 150, 0, 16, 16, 5), 2 } });
            add_object(s.model, "block3", { { box(160, 150, 0, 16, 16, 5), 3 } });
            s.apply(machine_config(H2D, 3, "1,2,2", { { "enable_support", "0" } }));
            s.export_gcode();
            CHECK(s.map() == std::vector<int>{ 1, 2, 2 });
            check_parts_reached(s);
            check_tower_matches(s);
            purge[on]  = tower_purge(s);
            length[on] = total_length(part_lines(s));
        }
        CAPTURE(purge[0], purge[1]);
        // Nothing of the parts is left out, and what no part takes is purged in the tower.
        CHECK_THAT(length[1], Catch::Matchers::WithinRel(length[0], 0.002));
        if (place == Place::Strip)
            CHECK_THAT(purge[1], Catch::Matchers::WithinRel(purge[0], 0.001));
        else
            CHECK(purge[1] < purge[0] - 50.);
    }
}

TEST_CASE("A part that takes a flush gets a nozzle that reaches it when its own filament prints nothing else", "[SupportReach][WipeTower][GCode]")
{
    // All of the first object may take a flush, so its filament is on no layer, and the only other one is on the right.
    const std::string map = GENERATE(std::string(), std::string("1,2"));
    DYNAMIC_SECTION((map.empty() ? "automatic map" : "manual map"))
    {
        Sliced s;
        add_object(s.model, "taker", { { box(4, 150, 0, 20, 20, 5), 1 } })->config.set_key_value("flush_into_objects", new ConfigOptionBool(true));
        add_object(s.model, "block", { { box(120, 150, 0, 16, 16, 5), 2 } });
        s.apply(machine_config(H2D, 2, map, { { "enable_support", "0" } }));
        s.export_gcode();
        double min_x = 1e9;
        for (const auto &[filament, lines] : part_lines(s))
            min_x = std::min(min_x, lines.min_x);
        CHECK(min_x < 6.);
        check_parts_reached(s);
    }
}

TEST_CASE("Print by object, one copy: infill whose filament is on no layer is printed by a nozzle that reaches it", "[SupportReach][WipeTower][GCode]")
{
    // Walls of filament 3 round infill of filament 1 in the left strip; filament 2 gets the other nozzle.
    Sliced       s;
    ModelObject *object = add_object(s.model, "both", { { box(4, 150, 0, 20, 20, 5), 3 }, { box(100, 150, 0, 16, 16, 5), 2 } });
    object->volumes.front()->config.set("sparse_infill_filament", 1);
    object->config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
    s.apply(machine_config(H2D, 3, "", { { "enable_support", "0" }, { "print_sequence", "by object" } }));
    s.export_gcode();
    CHECK(s.map()[2] == 1);
    CHECK(s.map()[1] == 2);
    check_parts_reached(s);
}

TEST_CASE("Moving an object makes the automatic map and the flushes again", "[SupportReach][ToolOrdering][Print]")
{
    Sliced       s;
    ModelObject *first = add_object(s.model, "first", { { box(4, 150, 0, 20, 20, 5), 1 } });
    first->instances.front()->set_offset(Vec3d(60., 0., 0.));
    add_object(s.model, "block2", { { box(120, 150, 0, 16, 16, 5), 2 } });
    auto slice = [&s](const DynamicPrintConfig &cfg) {
        s.result = std::make_shared<GCodeProcessorResult>();
        s.apply(cfg);
        s.export_gcode();
    };
    auto tower_step = [&s]() { return s.print.step_state_with_timestamp(psWipeTower).timestamp; };
    SECTION("walls into the left strip, automatic map")
    {
        const DynamicPrintConfig cfg = machine_config(H2D, 2, "", { { "enable_support", "0" } });
        slice(cfg);
        REQUIRE(s.map() == std::vector<int>{ 2, 1 });
        // Nothing moved, or not out of any nozzle's reach: planned once.
        const auto planned = tower_step();
        s.print.process();
        CHECK(tower_step() == planned);
        first->instances.front()->set_offset(Vec3d(50., 0., 0.));
        slice(cfg);
        CHECK(tower_step() == planned);

        first->instances.front()->set_offset(Vec3d(0., 0., 0.));
        slice(cfg);
        CHECK(s.map() == std::vector<int>{ 1, 2 });
        check_parts_reached(s);
        check_tower_matches(s);
        first->instances.front()->set_offset(Vec3d(60., 0., 0.));
        slice(cfg);
        CHECK(s.map() == std::vector<int>{ 2, 1 });
    }
    SECTION("infill that takes a flush into the left strip, manual map")
    {
        first->config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
        add_object(s.model, "block3", { { box(160, 150, 0, 16, 16, 5), 3 } });
        const DynamicPrintConfig cfg = machine_config(H2D, 3, "1,2,2", { { "enable_support", "0" } });
        slice(cfg);
        const double purge = tower_purge(s);
        const auto   planned = tower_step();
        s.print.process();
        CHECK(tower_step() == planned);
        first->instances.front()->set_offset(Vec3d(0., 0., 0.));
        slice(cfg);
        check_parts_reached(s);
        check_tower_matches(s);
        CHECK(tower_purge(s) > purge);
    }
}

namespace {

// The G-code of a plate, line by line, without the header's time stamp.
std::vector<std::string> gcode_lines(Sliced &s, const DynamicPrintConfig &cfg)
{
    s.apply(cfg);
    s.print.process();
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("supreach_%%%%-%%%%.gcode");
    s.result = std::make_shared<GCodeProcessorResult>();
    s.print.export_gcode(path.string(), s.result.get(), nullptr);
    std::vector<std::string> lines;
    {
        boost::filesystem::ifstream in(path);
        for (std::string line; std::getline(in, line);)
            if (line.find("generated by") == std::string::npos)
                lines.push_back(line);
    }
    boost::system::error_code ec;
    boost::filesystem::remove(path, ec);
    return lines;
}

void two_blocks(Model &model)
{
    add_object(model, "block1", { { box(100, 150, 0, 16, 16, 2), 1 } });
    add_object(model, "block2", { { box(200, 150, 0, 16, 16, 2), 2 } });
}

// `s` was sliced before; slicing `cfg` with it gives what a new print of the same plate gives.
void check_reslice_is_fresh(Sliced &s, const DynamicPrintConfig &cfg)
{
    std::vector<std::string> again, fresh;
    REQUIRE_NOTHROW(again = gcode_lines(s, cfg));
    Sliced other;
    other.model = s.model;
    REQUIRE_NOTHROW(fresh = gcode_lines(other, cfg));
    CHECK(s.map() == other.map());
    const auto differ = std::mismatch(again.begin(), again.end(), fresh.begin(), fresh.end());
    CHECK((differ.first == again.end() ? "(end)" : *differ.first) == (differ.second == fresh.end() ? "(end)" : *differ.second));
}

} // namespace

TEST_CASE("Moving the prime tower into one nozzle's strip and back makes the automatic map again", "[SupportReach][WipeTower][TowerReach][Regression]")
{
    // By object, the tower of a single object.
    const bool by_object = GENERATE(false, true);
    CAPTURE(by_object);
    Sliced s;
    if (by_object)
        add_object(s.model, "both", { { box(100, 150, 0, 16, 16, 2), 1 }, { box(200, 150, 0, 16, 16, 2), 2 } });
    else
        two_blocks(s.model);
    const auto at = [by_object](double x) {
        return machine_config(H2D, 2, "", { { "enable_support", "0" }, { "wipe_tower_x", std::to_string(x) }, { "print_sequence", by_object ? "by object" : "by layer" } });
    };
    const auto tower_step = [&s]() { return s.print.step_state_with_timestamp(psWipeTower).timestamp; };
    gcode_lines(s, at(150.));
    const std::vector<int> both = s.map();
    REQUIRE(both.front() != both.back());
    // A move both nozzles still reach keeps the map and the tower.
    const auto planned = tower_step();
    check_reslice_is_fresh(s, at(170.));
    CHECK(tower_step() == planned);
    // Only the left nozzle, only the right one, both.
    check_reslice_is_fresh(s, at(5.));
    CHECK(s.map() == std::vector<int>{ 1, 1 });
    const auto in_strip = tower_step();
    check_reslice_is_fresh(s, at(8.));
    CHECK(tower_step() == in_strip);
    check_reslice_is_fresh(s, at(300.));
    CHECK(s.map() == std::vector<int>{ 2, 2 });
    check_reslice_is_fresh(s, at(150.));
    CHECK(s.map() == both);
}

TEST_CASE("Moving the prime tower with a manual map plans it once", "[SupportReach][WipeTower][TowerReach]")
{
    Sliced s;
    two_blocks(s.model);
    const auto at = [](const std::string &x) { return machine_config(H2D, 2, "1,1", { { "enable_support", "0" }, { "wipe_tower_x", x } }); };
    gcode_lines(s, at("150"));
    const auto planned = s.print.step_state_with_timestamp(psWipeTower).timestamp;
    check_reslice_is_fresh(s, at("5"));
    CHECK(s.map() == std::vector<int>{ 1, 1 });
    CHECK(s.print.step_state_with_timestamp(psWipeTower).timestamp == planned);
}

// The size the grouping knows before slicing and the size the tower gets are not the same, nor is the size it knows with
// the filaments on one nozzle and on two.
TEST_CASE("Moving the prime tower by the edge of a nozzle's reach re-slices as a fresh slice", "[SupportReach][WipeTower][TowerReach][Regression][slow]")
{
    const Machine    &machine = *GENERATE(&H2D, &H2C);
    const std::string wall    = GENERATE(as<std::string>{}, "rectangle", "rib");
    const double      edge    = GENERATE(25., 325.);
    CAPTURE(machine.name, wall, edge);
    const auto at = [&](double x) {
        return machine_config(machine, 2, "", { { "enable_support", "0" }, { "wipe_tower_wall_type", wall }, { "wipe_tower_x", std::to_string(x) } });
    };
    // Where the tower's own side meets the edge, from its size in the middle of the bed.
    Sliced s;
    two_blocks(s.model);
    REQUIRE(at(150.).option<ConfigOptionInts>("filament_map")->values.size() < 2); // one entry stands for both filaments
    gcode_lines(s, at(150.));
    const double brim = s.print.wipe_tower_data().brim_width;
    const double x    = edge < 100. ? edge + brim : edge - brim - s.print.wipe_tower_data().width;
    std::set<std::vector<int>> maps;
    for (int step = -4; step <= 4; ++step) {
        CAPTURE(step, x);
        Sliced fresh;
        fresh.model = s.model;
        std::string error, again_error;
        std::vector<std::string> expected, again;
        // Next to the edge both may refuse the plate, in the same words.
        try { expected = gcode_lines(fresh, at(x + step)); } catch (const std::exception &e) { error = e.what(); }
        try { again = gcode_lines(s, at(x + step)); } catch (const std::exception &e) { again_error = e.what(); }
        CHECK(again_error == error);
        CHECK((again == expected));
        if (error.empty())
            maps.insert(s.map());
    }
    CHECK(maps.size() > 1);
}

// A brim that ends at the tower, out in the strip of one nozzle, was taken for one that had changed reach on every slice.
TEST_CASE("A brim beside a prime tower in one nozzle's strip does not plan the tower again", "[SupportReach][BrimSkirtReach][WipeTower][TowerReach][Regression]")
{
    const std::string wall = GENERATE(as<std::string>{}, "rectangle", "rib");
    CAPTURE(wall);
    Sliced       s;
    ModelObject *part = add_object(s.model, "part", { { box(30, 158, 0, 4, 4, 2), 1 } });
    part->config.set_key_value("brim_type", new ConfigOptionEnum<BrimType>(btOuterOnly));
    part->config.set_key_value("brim_width", new ConfigOptionFloat(8.));
    part->config.set_key_value("brim_object_gap", new ConfigOptionFloat(0.));
    add_object(s.model, "block2", { { box(200, 150, 0, 16, 16, 2), 2 } });
    const DynamicPrintConfig cfg = machine_config(H2D, 2, "", { { "enable_support", "0" }, { "wipe_tower_wall_type", wall }, { "prime_tower_width", "20" },
                                                                { "prime_tower_brim_width", "3" }, { "wipe_tower_x", "4" }, { "wipe_tower_y", "148" } });
    gcode_lines(s, cfg);
    CHECK(s.map() == std::vector<int>{ 1, 1 });
    const auto planned = s.print.step_state_with_timestamp(psWipeTower).timestamp;
    s.print.process();
    CHECK(s.print.step_state_with_timestamp(psWipeTower).timestamp == planned);
}

TEST_CASE("Support above a nozzle's height limit is not that nozzle's", "[SupportReach]")
{
    Sliced s;
    post_and_block(s.model, 64.);
    // Not validated: only what the nozzles reach is read.
    s.print.is_BBL_printer() = true;
    s.print.set_status_silent();
    s.print.apply(s.model, machine_config(H2D, 2, "", { { "extruder_printable_height", "2,325" } }));
    s.print.process();
    const SupportReach reach(s.print);
    REQUIRE(reach.active());
    CHECK(reach.all_extruders() == 3);
    const PrintObject &post = *s.print.objects().front();
    REQUIRE(post.support_layers().size() > 10);
    for (const SupportLayer *layer : post.support_layers())
        if (!layer->support_fills.entities.empty()) {
            CAPTURE(layer->print_z);
            CHECK(reach.extruders_reaching(post, *layer, true, true) == (layer->print_z > 2.01 ? 2u : 3u));
        }
}

TEST_CASE("Printers whose nozzles all reach the same have no support reach", "[SupportReach]")
{
    Sliced s;
    post_and_block(s.model);
    DynamicPrintConfig cfg = machine_config(H2D, 2, "1,2");
    s.print.set_status_silent();
    s.print.is_BBL_printer() = false;
    s.print.apply(s.model, cfg);
    CHECK_FALSE(SupportReach(s.print).active());
    CHECK(tool_ordering_reach(s.print).empty());

    s.print.is_BBL_printer() = true;
    CHECK(SupportReach(s.print).active());
    cfg.set_deserialize_strict({ { "extruder_printable_area", "0x0,350x0,350x320,0x320#0x0,350x0,350x320,0x320" }, { "extruder_printable_height", "325,325" } });
    s.print.apply(s.model, cfg);
    CHECK_FALSE(SupportReach(s.print).active());
}

namespace {

// The nozzle temperatures `filament` (0-based) lays each object's lines at above the first layers, objects told apart by
// X (the first one is left of `split`). Read from the G-code: a Bambu printer's M104 / M109 names a physical nozzle, and its
// filament change heats the next filament's to the P of M620.10 A1.
struct Temperatures
{
    std::set<int> support, first_walls, second_walls, tower;
};

Temperatures printed_temperatures(const Sliced &s, int filament, double split)
{
    Temperatures             out;
    const std::vector<int>   map      = s.map();
    const std::vector<int>  &physical = s.print.config().physical_extruder_map.values;
    std::map<int, int>       nozzle_temperature;
    int                      current = -1, next_temperature = -1;
    double                   x = 0., z = 0.;
    std::string              feature;
    auto nozzle_of = [&](int f) { return physical.at(size_t(map.at(size_t(f)) - 1)); };
    auto word      = [](const std::string &line, char letter, double &value) {
        const size_t at = line.find(std::string(" ") + letter);
        if (at == std::string::npos)
            return false;
        value = std::atof(line.c_str() + at + 2);
        return true;
    };
    std::istringstream in(s.gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        double v = 0.;
        if (line.rfind("; FEATURE: ", 0) == 0)
            feature = line.substr(11);
        else if (line.rfind("; Z_HEIGHT: ", 0) == 0)
            z = std::atof(line.c_str() + 12);
        line = line.substr(0, line.find(';'));
        if (line.rfind("M620.10 A1", 0) == 0) {
            if (word(line, 'P', v))
                next_temperature = int(v);
        } else if (line.size() > 1 && line[0] == 'T' && std::isdigit((unsigned char) line[1])) {
            if (const int f = std::atoi(line.c_str() + 1); f < int(map.size())) {
                current = f;
                if (next_temperature > 0)
                    nozzle_temperature[nozzle_of(f)] = next_temperature;
                next_temperature = -1;
            }
        } else if (line.rfind("M104 ", 0) == 0 || line.rfind("M109 ", 0) == 0) {
            double nozzle = current >= 0 ? nozzle_of(current) : -1;
            word(line, 'T', nozzle);
            if (word(line, 'S', v))
                nozzle_temperature[int(nozzle)] = int(v);
        } else if (line.rfind("G1 ", 0) == 0 || line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0) {
            const bool moves = word(line, 'X', x);
            if (!moves || !word(line, 'E', v) || v <= 0. || current != filament || z < 0.5)
                continue;
            const int t = nozzle_temperature.count(nozzle_of(current)) != 0 ? nozzle_temperature[nozzle_of(current)] : -1;
            if (feature.rfind("Support", 0) == 0)
                out.support.insert(t);
            else if (feature == "Prime tower")
                out.tower.insert(t);
            else if (feature == "Outer wall")
                (x < split ? out.first_walls : out.second_walls).insert(t);
        }
    }
    return out;
}

void set_change(ModelObject *object, int degrees, bool in_layers = false, int filament = 0)
{
    object->config.set("obj_nozzle_temperature_delta", degrees);
    object->config.set("obj_temperature_change_in_layers", in_layers);
    object->config.set("obj_override_filament", filament);
}

} // namespace

TEST_CASE("Print by object: an object's nozzle temperature reaches its support in another object's filament",
          "[SupportReach][ObjectFilamentOverrides][ObjectTemperatureSupport][GCode][slow]")
{
    const std::set<int> own{ 220 }, table{ 230 }, block{ 215 };
    const bool          tower = GENERATE(false, true);
    CAPTURE(tower);
    Sliced       s;
    ModelObject *guest = roof_on_leg(s.model, BESIDE_STRIP, 1, 1);
    ModelObject *host  = add_object(s.model, "block", { { box(200, 150, 0, 16, 16, 5), 2 } });
    DynamicPrintConfig cfg = machine_config(H2D, 2, "2,1", SPREAD + Settings{ { "print_sequence", "by object" }, { "nozzle_temperature_range_high", "240" },
                                            { "enable_prime_tower", tower ? "1" : "0" }, { "prime_tower_per_object", tower ? "1" : "0" } });
    for (const char *key : { "nozzle_temperature", "nozzle_temperature_initial_layer" })
        for (int &t : cfg.option<ConfigOptionInts>(key)->values)
            t = 220;
    set_change(guest, 10);
    s.apply(cfg);
    s.export_gcode();
    REQUIRE(support_lines(s).at(1).length > 10.); // some of the table's support is in the block's filament
    Temperatures second = printed_temperatures(s, 1, 150.);
    CHECK(second.support == table);
    CHECK(second.second_walls == own);
    CHECK(printed_temperatures(s, 0, 150.).first_walls == table);
    CHECK(s.print.object_temperature_deltas().ignored.empty());

    // The block gets a change of its own: each object keeps its own.
    set_change(host, -5);
    s.apply(cfg);
    s.export_gcode();
    second = printed_temperatures(s, 1, 150.);
    CHECK(second.support == table);
    CHECK(second.second_walls == block);

    // Only for the block's filament.
    set_change(guest, 10, false, 2);
    s.apply(cfg);
    s.export_gcode();
    CHECK(printed_temperatures(s, 1, 150.).support == table);
    CHECK(printed_temperatures(s, 1, 150.).second_walls == block);
    CHECK(printed_temperatures(s, 0, 150.).first_walls == own);

    // Nothing left of it.
    set_change(guest, 0);
    set_change(host, 0);
    s.apply(cfg);
    s.export_gcode();
    CHECK(printed_temperatures(s, 1, 150.).support == own);
    CHECK(printed_temperatures(s, 1, 150.).second_walls == own);
}

TEST_CASE("By layer: an object's nozzle temperature and its support in another object's filament",
          "[SupportReach][ObjectFilamentOverrides][ObjectTemperatureSupport][GCode][slow]")
{
    using Ignored = ObjectTemperatureDeltas::Ignored;
    const std::set<int> own{ 220 };
    const bool          tower = GENERATE(false, true);
    CAPTURE(tower);
    Sliced s;
    // Both nozzles reach the post's support: it goes to the filament the layer starts with, the block's on every other layer.
    post_and_block(s.model, 64.);
    ModelObject       *post = s.model.objects[0], *other = s.model.objects[1];
    DynamicPrintConfig cfg = machine_config(H2D, 2, "1,2", { { "nozzle_temperature_range_high", "240" }, { "enable_prime_tower", tower ? "1" : "0" } });
    for (const char *key : { "nozzle_temperature", "nozzle_temperature_initial_layer" })
        for (int &t : cfg.option<ConfigOptionInts>(key)->values)
            t = 220;
    auto run = [&]() {
        s.apply(cfg);
        s.export_gcode();
        REQUIRE(support_lines(s).count(1) == 1);
        const Temperatures t = printed_temperatures(s, 1, 90.);
        CHECK(t.tower == (tower ? own : std::set<int>()));
        return t;
    };
    // Without the opt-in the support stays at the filament's temperature, and the notice says so.
    set_change(post, 10);
    Temperatures t = run();
    CHECK(t.support == own);
    CHECK(t.second_walls == own);
    {
        const std::vector<ObjectTemperatureDeltas::IgnoredEntry> &ignored = s.print.object_temperature_deltas().ignored;
        REQUIRE(ignored.size() == 1);
        CHECK(ignored.front() == ObjectTemperatureDeltas::IgnoredEntry{ Ignored::SharedByLayer, 1, 10, "post" });
    }
    CHECK(s.print.object_temperature_deltas().plate == std::map<unsigned int, int>{ { 0u, 10 } });

    // With it: the object's temperature on its support only.
    set_change(post, 10, true);
    t = run();
    CHECK(t.support == std::set<int>{ 230 });
    CHECK(t.second_walls == own);
    CHECK(s.print.object_temperature_deltas().ignored.empty());

    // The same change on both objects: the whole plate, as before.
    set_change(other, 10);
    s.apply(cfg);
    s.export_gcode();
    t = printed_temperatures(s, 1, 90.);
    CHECK(t.support == std::set<int>{ 230 });
    CHECK(t.second_walls == std::set<int>{ 230 });
    CHECK(s.print.object_temperature_deltas().plate == std::map<unsigned int, int>{ { 0u, 10 }, { 1u, 10 } });

    // The block's own change on its own filament still works: the post's support takes nothing away and adds nothing to it.
    set_change(other, -5);
    s.apply(cfg);
    s.export_gcode();
    t = printed_temperatures(s, 1, 90.);
    CHECK(t.support == std::set<int>{ 230 });
    CHECK(t.second_walls == std::set<int>{ 215 });
    CHECK(t.tower == (tower ? std::set<int>{ 215 } : std::set<int>()));
    CHECK(s.print.object_temperature_deltas().plate == std::map<unsigned int, int>{ { 0u, 10 }, { 1u, -5 } });
    CHECK(s.print.object_temperature_deltas().ignored.empty());
    // Without the opt-in the post's support has the block's temperature.
    set_change(post, 10);
    s.apply(cfg);
    s.export_gcode();
    t = printed_temperatures(s, 1, 90.);
    CHECK(t.support == std::set<int>{ 215 });
    CHECK(t.second_walls == std::set<int>{ 215 });
    CHECK(s.print.object_temperature_deltas().ignored.size() == 1);

    // Support with a filament of its own object: nothing to say.
    set_change(other, 0);
    set_change(post, 10);
    post->config.set("support_filament", 1);
    post->config.set("support_interface_filament", 1);
    s.apply(cfg);
    s.export_gcode();
    CHECK(s.print.object_temperature_deltas().ignored.empty());
    CHECK(printed_temperatures(s, 0, 90.).support == std::set<int>{ 230 });
}
