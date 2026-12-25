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

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <set>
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
        auto purged = [](const Sliced &s) {
            double sum = 0.;
            for (const auto &layer : s.print.wipe_tower_data().tool_changes)
                for (const WipeTower::ToolChangeResult &change : layer)
                    sum += change.purge_volume;
            return sum;
        };
        double purge[2];
        for (int into_support : { 0, 1 }) {
            Sliced s;
            post_and_block(s.model, strip ? 4. : 64.);
            add_object(s.model, "block3", { { box(140, 150, 0, 16, 16, 5), 3 } });
            s.apply(machine_config(H2D, 3, "1,2,2", { { "flush_into_support", std::to_string(into_support) } }));
            s.export_gcode();
            purge[into_support] = purged(s);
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
    CHECK(support_reach_by_layer(s.print).empty());

    s.print.is_BBL_printer() = true;
    CHECK(SupportReach(s.print).active());
    cfg.set_deserialize_strict({ { "extruder_printable_area", "0x0,350x0,350x320,0x320#0x0,350x0,350x320,0x320" }, { "extruder_printable_height", "325,325" } });
    s.print.apply(s.model, cfg);
    CHECK_FALSE(SupportReach(s.print).active());
}
