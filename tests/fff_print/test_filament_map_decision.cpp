#include <catch2/catch.hpp>

#include "libslic3r/BrimSkirtReach.hpp"
#include "libslic3r/FilamentMapDecision.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// H2D with another nozzle size (or process) left than right: Print::apply() decides the automatic filament map before the
// plate is cut (FilamentMapDecision.hpp), so every part is cut for the nozzle that prints it. The left nozzle reaches
// X 0..325, the right one X 25..350. Filaments and nozzles are 1-based here; 1 = left.
// tests/design_h2d_reach_and_nozzle_size.md, option A; tests/recipes_h2d_grouping_faults.md, 6.

namespace {

PresetBundle &decision_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("mapdecision_%%%%-%%%%");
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

using Settings = std::vector<std::pair<std::string, std::string>>;

struct Printer
{
    std::string printer, process, filament;
};
const Printer H2D{ "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D" };
const Printer X2D{ "Bambu Lab X2D 0.4 nozzle", "0.20mm Standard @BBL X2D", "Bambu PLA Basic @BBL X2D 0.4 nozzle" };

// `saved_map` is what the project holds when the per-nozzle values are filled in: the last slice's map.
DynamicPrintConfig plate_config(const Nozzles &nozzles, size_t filaments, const std::vector<int> &saved_map = { 1 },
                                const Settings &settings = {}, const Printer &printer = H2D)
{
    PresetBundle &b = decision_bundle();
    REQUIRE(b.printers.select_preset_by_name(printer.printer, true));
    REQUIRE(b.prints.select_preset_by_name(printer.process, true));
    REQUIRE(b.filaments.select_preset_by_name(printer.filament, true));
    b.filament_presets = { printer.filament };
    const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043", "#E0D019" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(filaments, "#FFFFFF"));
    b.filament_presets = std::vector<std::string>(filaments, printer.filament);
    b.project_config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats(nozzles.sizes.empty() ? std::vector<double>{ 0. } : nozzles.sizes));
    b.project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings(nozzles.processes));
    b.project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(nozzles.changes));
    b.project_config.set_key_value("filament_map", new ConfigOptionInts(saved_map));
    DynamicPrintConfig cfg = b.full_config_secure();
    b.project_config.set_key_value("nozzle_diameter_override", new ConfigOptionFloats{ 0. });
    b.project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings());
    b.project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings());
    b.project_config.set_key_value("filament_map", new ConfigOptionInts{ 1 });
    std::string flush;
    for (size_t from = 0; from < filaments; ++from)
        for (size_t to = 0; to < filaments; ++to)
            flush += (flush.empty() ? "" : ",") + std::string(from == to ? "0" : "200");
    cfg.set_deserialize_strict({ { "wipe_tower_x", 150. }, { "wipe_tower_y", 200. }, { "flush_volumes_matrix", flush }, { "flush_multiplier", "1" },
                                 { "brim_type", "no_brim" }, { "skirt_loops", 0 } });
    cfg.set_key_value("filament_colour", new ConfigOptionStrings(std::vector<std::string>(colours.begin(), colours.begin() + filaments)));
    for (const auto &[key, value] : settings)
        cfg.set_deserialize_strict(key, value);
    return cfg;
}

const std::string BY_LAYER = "by layer", BY_OBJECT = "by object";

Settings manual(const std::string &map) { return { { "filament_map_mode", "Manual" }, { "filament_map", map } }; }

TriangleMesh box(double x, double y, double z, double sx, double sy, double sz)
{
    TriangleMesh mesh = make_cube(sx, sy, sz);
    mesh.translate(float(x), float(y), float(z));
    return mesh;
}

ModelObject *add_object(Model &model, const std::vector<std::pair<TriangleMesh, int>> &parts)
{
    ModelObject *object = model.add_object();
    object->name        = "object" + std::to_string(model.objects.size());
    for (const auto &[mesh, filament] : parts)
        object->add_volume(mesh)->config.set("extruder", filament);
    object->config.set("extruder", parts.front().second);
    object->add_instance();
    return object;
}

ModelObject *add_box(Model &model, double x, int filament, double y = 150.)
{
    return add_object(model, { { box(x, y, 0, 16, 16, 2), filament } });
}

// Boxes in the strips only one nozzle reaches: the left one prints `left`, the right one `right`.
void add_strip_boxes(Model &model, int left, int right)
{
    add_box(model, 4., left);
    add_box(model, 330., right);
}

struct Sliced
{
    Print                    print;
    std::vector<std::string> gcode;      // without the time stamp
    std::map<int, float>     wall_width; // of each filament's outer walls above the first layer
    std::map<int, std::pair<float, float>> reach; // of everything each filament prints but the purge line, X
    std::vector<int>         map;

    Print::ApplyStatus apply(const Model &model, const DynamicPrintConfig &cfg)
    {
        print.is_BBL_printer() = true;
        print.set_status_silent();
        return print.apply(model, cfg);
    }

    Sliced &slice(const Model &model, const DynamicPrintConfig &cfg)
    {
        this->apply(model, cfg);
        REQUIRE(print.validate().string == "");
        REQUIRE_NOTHROW(print.process());
        const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("mapdec_%%%%-%%%%.gcode");
        GCodeProcessorResult          result;
        print.export_gcode(path.string(), &result, nullptr);
        gcode.clear();
        {
            boost::filesystem::ifstream in(path);
            for (std::string line; std::getline(in, line);)
                if (line.find("generated by") == std::string::npos)
                    gcode.push_back(line);
        }
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
        wall_width.clear();
        reach.clear();
        Vec3f start = Vec3f::Zero();
        for (const GCodeProcessorResult::MoveVertex &m : result.moves) {
            if (m.actual_speed_point || m.type == EMoveType::Seam)
                continue;
            if (m.type == EMoveType::Extrude && !m.prepare_stage && m.extrusion_role != erCustom && m.extrusion_role != erNone) {
                const int filament = int(m.extruder_id) + 1;
                if (m.extrusion_role == erExternalPerimeter && m.position.z() > 0.5f)
                    wall_width[filament] = std::max(wall_width[filament], m.width);
                auto [it, first] = reach.try_emplace(filament, 1e9f, -1e9f);
                for (const float x : { start.x(), m.position.x() }) {
                    it->second.first  = std::min(it->second.first, x);
                    it->second.second = std::max(it->second.second, x);
                }
            }
            start = m.position;
        }
        map = print.config().filament_map.values;
        return *this;
    }
};

// The first line that differs, or "".
std::string first_difference(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    const auto differ = std::mismatch(a.begin(), a.end(), b.begin(), b.end());
    if (differ.first == a.end() && differ.second == b.end())
        return "";
    return (differ.first == a.end() ? "(end)" : *differ.first) + " | " + (differ.second == b.end() ? "(end)" : *differ.second);
}

// Every filament was cut for the nozzle that prints it, on every layer, and stays where that nozzle reaches.
void check_cut_for_its_nozzle(const Sliced &s, const Nozzles &nozzles = MIXED)
{
    const auto grouping = s.print.get_layered_nozzle_group_result();
    REQUIRE(grouping != nullptr);
    const std::vector<int> printed = grouping->get_extruder_map(true);
    for (const unsigned int filament : grouping->get_used_filaments()) {
        CAPTURE(filament);
        CHECK(int(nozzle_for_filament(s.print.full_print_config(), filament + 1)) == printed[filament]);
        CHECK(s.map[filament] == printed[filament] + 1);
    }
    for (const auto &[filament, width] : s.wall_width) {
        CAPTURE(filament, s.map);
        if (!nozzles.sizes.empty())
            CHECK_THAT(width, WithinAbs(s.map[size_t(filament - 1)] == 2 ? 0.62 : 0.42, 0.02));
    }
    for (const auto &[filament, x] : s.reach) {
        CAPTURE(filament, x.first, x.second, s.map);
        if (s.map[size_t(filament - 1)] == 2)
            CHECK(x.first >= 24.9f);
        else
            CHECK(x.second <= 325.1f);
    }
}

// What the app does after a slice: the computed map goes into the project, and the next slice is filled for it.
void check_slicing_again_changes_nothing(Sliced &s, const Model &model, const Nozzles &nozzles, size_t filaments, const Settings &settings)
{
    const std::vector<std::string> first = s.gcode;
    const std::vector<int>         map   = s.map;
    for (int again = 0; again < 2; ++again) {
        CAPTURE(again);
        const DynamicPrintConfig next = plate_config(nozzles, filaments, s.map, settings);
        CHECK(s.apply(model, next) == Print::APPLY_STATUS_UNCHANGED);
        s.slice(model, next);
        CHECK(s.map == map);
        CHECK(first_difference(s.gcode, first) == "");
    }
    // A new print that starts from the stored map, and one that starts from the opposite of it.
    std::vector<int> opposite = map;
    for (int &nozzle : opposite)
        nozzle = 3 - nozzle;
    for (const std::vector<int> &saved : { map, opposite }) {
        CAPTURE(saved);
        Sliced fresh;
        fresh.slice(model, plate_config(nozzles, filaments, saved, settings));
        CHECK(fresh.map == map);
        CHECK(first_difference(fresh.gcode, first) == "");
    }
}

} // namespace

TEST_CASE("Two nozzle sizes, automatic map: each part is cut for the nozzle that prints it", "[FilamentMapDecision][GCode][slow]")
{
    const std::string sequence = GENERATE(BY_LAYER, BY_OBJECT);
    const size_t      filaments = GENERATE(2, 3);
    DYNAMIC_SECTION(sequence << ", " << filaments << " filaments")
    {
        // Recipe 6: filament 1 only the right nozzle (0.6) can print, filament 2 only the left one (0.4).
        Model model;
        add_strip_boxes(model, 2, 1);
        if (filaments == 3)
            add_box(model, 160., 3, 60.);
        const Settings settings{ { "print_sequence", sequence } };
        Sliced         s;
        s.slice(model, plate_config(MIXED, filaments, { 1 }, settings));
        CHECK(s.print.filament_map_decided());
        CHECK(s.map[0] == 2);
        CHECK(s.map[1] == 1);
        check_cut_for_its_nozzle(s);
        check_slicing_again_changes_nothing(s, model, MIXED, filaments, settings);
    }
}

TEST_CASE("One nozzle size with a process per nozzle, automatic map: each part takes its nozzle's process", "[FilamentMapDecision][GCode]")
{
    Model model;
    add_strip_boxes(model, 2, 1);
    Sliced s;
    s.slice(model, plate_config(STRONG, 2));
    CHECK(s.map == std::vector<int>{ 2, 1 });
    check_cut_for_its_nozzle(s, STRONG);
    // As the same map set by hand.
    Sliced by_hand;
    by_hand.slice(model, plate_config(STRONG, 2, { 1 }, manual("2,1")));
    REQUIRE(s.print.objects().size() == by_hand.print.objects().size());
    std::set<int> top_layers;
    for (size_t o = 0; o < s.print.objects().size(); ++o) {
        const PrintRegionConfig &region = s.print.objects()[o]->printing_region(0).config();
        CHECK(region == by_hand.print.objects()[o]->printing_region(0).config());
        top_layers.insert(region.top_shell_layers.value);
    }
    CHECK(top_layers == std::set<int>{ 5, 6 });
    check_slicing_again_changes_nothing(s, model, STRONG, 2, {});
}

TEST_CASE("Two nozzle sizes: moving a part decides the map again, and it is the map of a fresh slice", "[FilamentMapDecision][GCode][slow]")
{
    Model        model;
    ModelObject *moved = add_box(model, 4., 1);
    add_box(model, 330., 2);
    Sliced     s;
    const auto check = [&](const std::vector<int> &map) {
        // The project keeps the map of the slice before.
        s.slice(model, plate_config(MIXED, 2, s.map.empty() ? std::vector<int>{ 1 } : s.map));
        CHECK(s.map == map);
        check_cut_for_its_nozzle(s);
        Sliced fresh;
        fresh.slice(model, plate_config(MIXED, 2));
        CHECK(fresh.map == map);
        CHECK(first_difference(s.gcode, fresh.gcode) == "");
    };
    check({ 1, 2 });
    // Both parts in the right strip, and back.
    moved->instances.front()->set_offset(Vec3d(326., 40., 0.));
    check({ 2, 2 });
    moved->instances.front()->set_offset(Vec3d::Zero());
    check({ 1, 2 });
    // The filaments swapped.
    model.objects[0]->volumes.front()->config.set("extruder", 2);
    model.objects[1]->volumes.front()->config.set("extruder", 1);
    check({ 2, 1 });
}

TEST_CASE("Two nozzle sizes: a map set by hand is kept, and a change to it cuts the plate again", "[FilamentMapDecision][GCode][slow]")
{
    Model model;
    add_box(model, 100., 1);
    add_box(model, 200., 2);
    const std::string sequence = GENERATE(BY_LAYER, BY_OBJECT);
    CAPTURE(sequence);
    const auto by_hand = [&](const std::string &map) {
        Settings settings = manual(map);
        settings.emplace_back("print_sequence", sequence);
        return plate_config(MIXED, 2, { 1 }, settings);
    };
    Sliced s;
    for (const std::vector<int> &map : std::vector<std::vector<int>>{ { 1, 2 }, { 2, 1 }, { 2, 2 }, { 1, 2 } }) {
        CAPTURE(map);
        const std::string text = std::to_string(map[0]) + "," + std::to_string(map[1]);
        s.slice(model, by_hand(text));
        CHECK_FALSE(s.print.filament_map_decided());
        CHECK(s.map == map);
        check_cut_for_its_nozzle(s);
        Sliced fresh;
        fresh.slice(model, by_hand(text));
        CHECK(first_difference(s.gcode, fresh.gcode) == "");
    }
    // To automatic and back.
    const Settings automatic{ { "print_sequence", sequence } };
    s.slice(model, plate_config(MIXED, 2, { 1, 2 }, automatic));
    CHECK(s.print.filament_map_decided());
    Sliced fresh;
    fresh.slice(model, plate_config(MIXED, 2, { 1 }, automatic));
    CHECK(first_difference(s.gcode, fresh.gcode) == "");
    s.slice(model, by_hand("2,1"));
    CHECK_FALSE(s.print.filament_map_decided());
    CHECK(s.map == std::vector<int>{ 2, 1 });
    check_cut_for_its_nozzle(s);
}

TEST_CASE("A map shorter than the filaments slices as the whole map", "[FilamentMapDecision][GCode]")
{
    // The missing filaments are on the master extruder, the H2D's right one.
    Model model;
    add_box(model, 100., 3);
    add_box(model, 200., 2);
    add_box(model, 260., 1);
    SECTION("print by object, one nozzle size")
    {
        std::vector<std::string> shorter, whole;
        {
            Sliced s;
            s.slice(model, plate_config(SAME, 3, { 1 }, { { "print_sequence", BY_OBJECT }, { "filament_map", "1" } }));
            CHECK(s.map == std::vector<int>{ 1, 2, 2 });
            shorter = s.gcode;
        }
        {
            Sliced s;
            s.slice(model, plate_config(SAME, 3, { 1 }, { { "print_sequence", BY_OBJECT }, { "filament_map", "1,2,2" } }));
            whole = s.gcode;
        }
        CHECK(first_difference(shorter, whole) == "");
    }
    SECTION("the prime tower estimate, which arrange reads from the settings as they are")
    {
        const Settings by_object{ { "print_sequence", BY_OBJECT } };
        const auto     estimate = [&by_object](const std::vector<int> &map) {
            const DynamicPrintConfig cfg = plate_config(SAME, 2, map, by_object);
            return estimate_wipe_tower_footprint(cfg, WipeTowerType::Type1, { 0, 1 }, 0.2, 10.);
        };
        const WipeTowerFootprint whole = estimate({ 1, 2 });
        CHECK_THAT(estimate({ 1 }).depth, WithinAbs(whole.depth, 1e-6));
        CHECK(estimate({ 1, 1 }).depth < whole.depth); // no nozzle change to purge for
    }
    SECTION("a manual map, two nozzle sizes")
    {
        Sliced s;
        s.slice(model, plate_config(MIXED, 3, { 1 }, manual("1")));
        CHECK(s.map == std::vector<int>{ 1, 2, 2 });
        check_cut_for_its_nozzle(s);
    }
}

TEST_CASE("Nozzles that cut alike leave the automatic map to the grouping", "[FilamentMapDecision]")
{
    Model model;
    add_strip_boxes(model, 2, 1);
    const auto decided = [&model](const DynamicPrintConfig &cfg) {
        Sliced s;
        s.apply(model, cfg);
        return s.print.filament_map_decided();
    };
    // The guard has teeth.
    REQUIRE(decided(plate_config(MIXED, 2)));
    REQUIRE(decided(plate_config(STRONG, 2)));
    CHECK_FALSE(decided(plate_config(SAME, 2)));
    CHECK_FALSE(decided(plate_config(SAME, 3)));
    CHECK_FALSE(decided(plate_config(SAME, 2, { 1 }, {}, X2D)));
    // The plate's process by name, and other speeds: they follow the grouping.
    CHECK_FALSE(decided(plate_config({ {}, { "", "0.20mm Standard @BBL H2D" }, {} }, 2)));
    CHECK_FALSE(decided(plate_config({ {}, {}, { "T2\nouter_wall_speed = 60" } }, 2)));
    // A High Flow nozzle next to a standard one.
    CHECK_FALSE(decided(plate_config(SAME, 2, { 1 }, { { "nozzle_volume_type", "Standard,High Flow" } })));
    // A map set by hand.
    CHECK_FALSE(decided(plate_config(MIXED, 2, { 1 }, manual("1,2"))));
    CHECK_FALSE(decided(plate_config(MIXED, 2, { 1 }, { { "filament_map_mode", "Nozzle Manual" }, { "filament_map", "1,2" } })));
}

TEST_CASE("The map decided before slicing is the one the grouping makes from the sliced layers", "[FilamentMapDecision][ToolOrdering]")
{
    // Four filaments on heights of their own, so which two share a nozzle changes how much is flushed.
    Model model;
    add_object(model, { { box(100, 60, 0, 16, 16, 3), 1 }, { box(100, 60, 3, 16, 16, 3), 2 } });
    add_object(model, { { box(140, 60, 0, 16, 16, 4), 3 }, { box(140, 60, 4, 16, 16, 2), 4 } });
    add_box(model, 180., 2, 60.);
    const DynamicPrintConfig cfg = plate_config(MIXED, 4, { 1 }, { { "flush_volumes_matrix", "0,100,500,200,300,0,250,600,150,400,0,350,450,120,220,0" } });
    Sliced                   s;
    s.slice(model, cfg);
    REQUIRE(s.print.filament_map_decided());
    std::vector<std::vector<unsigned int>> layers;
    for (const LayerTools &layer : s.print.get_tool_ordering())
        layers.push_back(layer.extruders);
    const std::vector<std::set<int>> none(2);
    const std::vector<int>           grouped =
        ToolOrdering::get_recommended_filament_maps(&s.print, layers, FilamentMapMode::fmmAutoForFlush, none, none, {}).get_extruder_map(false);
    CHECK(s.map == grouped);
}

TEST_CASE("Two nozzle sizes: supports, brims and the prime tower have a say in the map", "[FilamentMapDecision][SupportReach][BrimSkirtReach][TowerReach]")
{
    Model model;
    SECTION("a support filament goes to the nozzle that reaches the support")
    {
        // The roof ends short of the left strip, its support spreads into it.
        add_object(model, { { box(50, 150, 0, 16, 16, 4), 1 }, { box(26, 150, 4, 40, 16, 1), 1 } });
        add_box(model, 330., 2);
        Sliced s;
        s.slice(model, plate_config(MIXED, 2, { 1 }, { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_expansion", "4" },
                                                       { "support_filament", "1" }, { "support_interface_filament", "1" } }));
        CHECK(s.map == std::vector<int>{ 1, 2 });
        check_cut_for_its_nozzle(s);
    }
    SECTION("a brim is printed whole")
    {
        // Only the brim of the first box is in the left strip.
        add_box(model, 28., 1);
        add_box(model, 306., 2);
        Sliced s;
        s.slice(model, plate_config(MIXED, 2, { 1 }, { { "brim_type", "outer_only" }, { "brim_width", "8" }, { "brim_object_gap", "0" } }));
        CHECK(s.map == std::vector<int>{ 1, 2 });
        check_cut_for_its_nozzle(s);
        CHECK(s.reach.at(1).first < 22.f);
        CHECK(s.reach.at(2).second > 328.f);
    }
    SECTION("the prime tower in one nozzle's strip")
    {
        add_box(model, 100., 1);
        add_box(model, 200., 2);
        Sliced s;
        s.slice(model, plate_config(MIXED, 2, { 1 }, { { "wipe_tower_x", "5" } }));
        CHECK(s.map == std::vector<int>{ 1, 1 });
        check_cut_for_its_nozzle(s);
        s.slice(model, plate_config(MIXED, 2, s.map, { { "wipe_tower_x", "300" } }));
        CHECK(s.map == std::vector<int>{ 2, 2 });
        check_cut_for_its_nozzle(s);
        // Again within reach of both: as a fresh slice, not as the slice before.
        s.slice(model, plate_config(MIXED, 2, s.map));
        Sliced fresh;
        fresh.slice(model, plate_config(MIXED, 2));
        CHECK(s.map == fresh.map);
        CHECK(first_difference(s.gcode, fresh.gcode) == "");
    }
}

TEST_CASE("Two nozzle sizes: a painted colour goes to a nozzle that reaches the paint", "[FilamentMapDecision][Paint]")
{
    // Filament 2 is on no part, only painted on the box in the left strip.
    Model        model;
    ModelObject *bar    = add_object(model, { { box(4, 150, 0, 16, 16, 2), 1 } });
    ModelVolume *volume = bar->volumes.front();
    TriangleSelector selector(volume->mesh());
    for (int facet = 0; facet < int(volume->mesh().its.indices.size()); ++facet)
        selector.set_facet(facet, EnforcerBlockerType(2));
    REQUIRE(volume->mmu_segmentation_facets.set(selector));
    add_box(model, 330., 3);
    Sliced s;
    s.slice(model, plate_config(MIXED, 3, { 1 }));
    CHECK(s.map[1] == 1);
    CHECK(s.map[2] == 2);
    check_cut_for_its_nozzle(s);
}

TEST_CASE("Two nozzle sizes: the map follows the spools in the printer, also after a slice", "[FilamentMapDecision][ToolOrdering]")
{
    const auto spool = [](const std::string &colour) {
        DynamicPrintConfig tray;
        tray.set_key_value("filament_colour", new ConfigOptionStrings{ colour });
        tray.set_key_value("filament_type", new ConfigOptionStrings{ "PLA" });
        tray.set_key_value("tray_name", new ConfigOptionStrings{ "A1" });
        tray.set_key_value("filament_is_support", new ConfigOptionBools{ false });
        tray.set_key_value("filament_id", new ConfigOptionStrings{ "" });
        return std::vector<DynamicPrintConfig>{ tray };
    };
    Model model;
    add_box(model, 100., 1); // #E01919
    add_box(model, 200., 2); // #1943E0
    Sliced s;
    s.print.set_ultra_force_match_mode(true);
    s.print.set_ultra_ams_count({ "1#0|4#1", "1#0|4#1" });
    for (const std::vector<int> &map : std::vector<std::vector<int>>{ { 2, 1 }, { 1, 2 } }) {
        CAPTURE(map);
        std::vector<std::vector<DynamicPrintConfig>> spools(2);
        spools[size_t(map[0] - 1)] = spool("#E01919");
        spools[size_t(map[1] - 1)] = spool("#1943E0");
        s.print.set_extruder_filament_info(spools);
        s.slice(model, plate_config(MIXED, 2));
        CHECK(s.map == map);
        check_cut_for_its_nozzle(s);
        // The same spools again keep the slice.
        s.print.set_extruder_filament_info(spools);
        CHECK(s.apply(model, plate_config(MIXED, 2)) == Print::APPLY_STATUS_UNCHANGED);
    }
}

TEST_CASE("The arrangement keeps a filament off the nozzle that does not reach what it prints", "[FilamentMapDecision][DualNozzleSync]")
{
    using Limits = std::vector<std::set<int>>; // per nozzle, 0-based filaments
    const auto keep_off = [](const Model &model, const DynamicPrintConfig &cfg) {
        Sliced s;
        s.apply(model, cfg);
        return filaments_to_keep_off(s.print);
    };
    // The same for one nozzle size and two.
    const Nozzles nozzles = GENERATE(SAME, MIXED);
    Model         model;
    SECTION("walls")
    {
        add_strip_boxes(model, 2, 1);
        CHECK(keep_off(model, plate_config(nozzles, 2)) == Limits{ { 0 }, { 1 } });
    }
    SECTION("nothing to keep off in the middle of the bed")
    {
        add_box(model, 100., 1);
        add_box(model, 200., 2);
        CHECK(keep_off(model, plate_config(nozzles, 2)) == Limits{ {}, {} });
    }
    SECTION("a filament in both strips goes anywhere")
    {
        add_strip_boxes(model, 1, 1);
        add_box(model, 100., 2);
        CHECK(keep_off(model, plate_config(nozzles, 2)) == Limits{ {}, {} });
    }
    SECTION("support without a filament of its own")
    {
        add_object(model, { { box(50, 150, 0, 16, 16, 4), 1 }, { box(26, 150, 4, 40, 16, 1), 1 } });
        add_box(model, 200., 2);
        CHECK(keep_off(model, plate_config(nozzles, 2, { 1 }, { { "enable_support", "1" }, { "support_type", "normal(auto)" }, { "support_expansion", "4" } })) ==
              Limits{ {}, { 0 } });
    }
    SECTION("a brim")
    {
        add_box(model, 28., 1);
        add_box(model, 200., 2);
        CHECK(keep_off(model, plate_config(nozzles, 2, { 1 }, { { "brim_type", "outer_only" }, { "brim_width", "8" } })) == Limits{ {}, { 0 } });
    }
    SECTION("the prime tower")
    {
        add_box(model, 100., 1);
        add_box(model, 200., 2);
        CHECK(keep_off(model, plate_config(nozzles, 2, { 1 }, { { "wipe_tower_x", "5" } })) == Limits{ {}, { 0, 1 } });
        CHECK(keep_off(model, plate_config(nozzles, 2, { 1 }, { { "wipe_tower_x", "300" } })) == Limits{ { 0, 1 }, {} });
    }
}
