#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/WipeTower2.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

// Edge (U1 tower pre-cool, tests/design_u1_precool_preheat.md section 6, PR 2): with the printer's Enable pre-heating, a
// non-Bambu tool changer's Type 2 tower tells the outgoing tool to cool to its filament's precooling target when it starts
// its ram ("M400" + "M104 S<P> T<old> ;cooldown tower pre-cool"), P = max(target, ooze prevention's standby target), and
// may travel over the tower for the filament's travel time after the ram. Ooze prevention's standby line still follows.

using namespace Slic3r;

namespace {

const char *const U1_PRINTER  = "Snapmaker U1 (0.4 nozzle)";
const char *const U1_PROCESS  = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)";
const char *const U1_PETG     = "Generic PETG @U1 0.4 nozzle";

PresetBundle &u1_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("precool_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "Snapmaker", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

// The U1 with two PETG filaments and the prime tower; preheat_time 0 (no pre-heat backtrace, so no "removed M104").
DynamicPrintConfig u1_petg_config()
{
    PresetBundle &b = u1_bundle();
    REQUIRE(b.printers.select_preset_by_name(U1_PRINTER, true));
    REQUIRE(b.prints.select_preset_by_name(U1_PROCESS, true));
    REQUIRE(b.filaments.select_preset_by_name(U1_PETG, true));
    b.filament_presets = { U1_PETG };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = std::vector<std::string>(2, U1_PETG);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", "200" },
        { "wipe_tower_y", "200" },
        { "wipe_tower_rotation_angle", "0" },
        { "print_sequence", "by layer" },
        { "gcode_comments", "1" },
        { "preheat_time", "0" },
    });
    return cfg;
}

// Two 20 x 20 cubes, filament 1 on the first (heights[0] mm), filament 2 on the second.
void add_cubes(Model &model, const std::vector<double> &heights)
{
    for (size_t i = 0; i < heights.size(); ++i) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, float(heights[i] / 20.)));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i + 1);
        object->add_volume(cube);
        object->config.set("extruder", int(i + 1));
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(60. + 40. * double(i), 60., 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
}

std::string slice(const DynamicPrintConfig &cfg, const std::vector<double> &heights = { 1., 1. },
                  std::vector<StringObjectException> *warnings = nullptr)
{
    Model model;
    add_cubes(model, heights);
    Print print;
    print.apply(model, cfg);
    std::vector<StringObjectException> local_warnings;
    const StringObjectException        err = print.validate(warnings != nullptr ? warnings : &local_warnings);
    INFO(err.string);
    REQUIRE(err.string.empty());
    return Test::gcode(print);
}

std::vector<std::string> lines_of(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out.push_back(line);
    }
    return out;
}

bool is_precool(const std::string &line) { return line.rfind("M104", 0) == 0 && line.find("tower pre-cool") != std::string::npos; }

size_t count_lines(const std::vector<std::string> &lines, bool (*pred)(const std::string &))
{
    size_t n = 0;
    for (const std::string &l : lines)
        if (pred(l))
            ++n;
    return n;
}

size_t count_of(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

int value_of(const std::string &line, char letter)
{
    std::smatch m;
    const std::regex re(std::string("\\b") + letter + "(-?\\d+)");
    return std::regex_search(line, m, re) ? std::stoi(m[1]) : -1;
}

struct PreCoolHit
{
    int  tool        = -1;
    int  precool     = -1; // S of the pre-cool line
    int  standby     = -1; // S of the standby line that follows for the same tool
    bool m400_before = false;
    bool clean_order = false; // nothing else for that tool (no M104 / M109 T<tool>, no T<tool>) in between
    bool travel      = false; // "; tower pre-cool travel" between them
    bool preheat_next = false; // the pre-heat backtrace's line for the tool comes next (standby line removed)
};

std::vector<PreCoolHit> precool_hits(const std::vector<std::string> &lines)
{
    std::vector<PreCoolHit> hits;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!is_precool(lines[i]))
            continue;
        PreCoolHit hit;
        hit.tool        = value_of(lines[i], 'T');
        hit.precool     = value_of(lines[i], 'S');
        hit.m400_before = i > 0 && lines[i - 1].rfind("M400", 0) == 0;
        hit.clean_order = true;
        const std::string tool_select = "T" + std::to_string(hit.tool);
        for (size_t j = i + 1; j < lines.size(); ++j) {
            const std::string &l = lines[j];
            if (l.rfind("; tower pre-cool travel", 0) == 0)
                hit.travel = true;
            const bool temp_cmd = l.rfind("M104", 0) == 0 || l.rfind("M109", 0) == 0;
            if (temp_cmd && value_of(l, 'T') == hit.tool) {
                if (l.rfind("M104", 0) == 0 && l.find(";cooldown") != std::string::npos && l.find("tower pre-cool") == std::string::npos)
                    hit.standby = value_of(l, 'S');
                else if (l.rfind("M104", 0) == 0 && l.find("; preheat T") != std::string::npos)
                    hit.preheat_next = true;
                else
                    hit.clean_order = false;
                break;
            }
            if (l == tool_select || l.rfind(tool_select + " ", 0) == 0) {
                hit.clean_order = false;
                break;
            }
        }
        hits.push_back(hit);
    }
    return hits;
}

} // namespace

TEST_CASE("U1 tower pre-cool: off by default", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    REQUIRE_FALSE(cfg.opt_bool("enable_pre_heating"));
    const std::string gcode = slice(cfg);
    CHECK(count_of(gcode, "tower pre-cool") == 0);
    CHECK(count_of(gcode, ";cooldown") > 0); // ooze prevention's standby lines as before
}

TEST_CASE("U1 tower pre-cool: the line before each ram, then the unchanged standby", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "200,200" } });
    {
        PrintConfig print_config;
        print_config.apply(cfg, true);
        REQUIRE(WipeTower2::tower_precool_target(print_config, 0) == 200);
    }
    const std::string             gcode = slice(cfg);
    const std::vector<std::string> lines = lines_of(gcode);
    const std::vector<PreCoolHit>  hits  = precool_hits(lines);
    REQUIRE(hits.size() >= 2);
    for (const PreCoolHit &hit : hits) {
        CAPTURE(hit.tool, hit.precool, hit.standby);
        CHECK(hit.m400_before);
        CHECK(hit.clean_order);
        CHECK(hit.precool == 200);
        // PETG 255 with the U1's -150 delta: 105; S0 on the tool's last use.
        CHECK((hit.standby == 105 || hit.standby == 0));
        CHECK_FALSE(hit.travel);
    }
    // One pre-cool per standby line written at a tool change on the tower (every change rams: PETG multi-tool ramming).
    size_t standby_lines = 0;
    for (const std::string &l : lines)
        if (l.rfind("M104", 0) == 0 && l.find(";cooldown") != std::string::npos && l.find("tower pre-cool") == std::string::npos)
            ++standby_lines;
    CHECK(hits.size() == standby_lines);
}

TEST_CASE("U1 tower pre-cool: never above the standby target", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "80,80" } });
    const std::vector<PreCoolHit> hits = precool_hits(lines_of(slice(cfg)));
    REQUIRE_FALSE(hits.empty());
    for (const PreCoolHit &hit : hits) {
        CAPTURE(hit.tool, hit.precool, hit.standby);
        CHECK(hit.clean_order);
        if (hit.standby == 0)
            CHECK(hit.precool == 80); // last use: the target itself, the heater then goes off
        else
            CHECK(hit.precool == 105); // clamped to the standby target: the standby line does not heat it back up
    }
}

TEST_CASE("U1 tower pre-cool: the last use ends in S0", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "200,200" } });
    // Filament 1 stops after 1 mm, filament 2 goes on to 2 mm: T0's last change puts it to S0.
    const std::vector<PreCoolHit> hits = precool_hits(lines_of(slice(cfg, { 1., 2. })));
    bool last_use = false;
    for (const PreCoolHit &hit : hits)
        if (hit.tool == 0 && hit.standby == 0) {
            last_use = true;
            CHECK(hit.precool == 200);
        }
    CHECK(last_use);
}

TEST_CASE("U1 tower pre-cool: first layer temperature", "[U1TowerPreCool]")
{
    // 255 on the first layer, 240 above; a 245 target is below the print temperature only on the first layer.
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" },
                                 { "filament_pre_cooling_temperature", "245,245" },
                                 { "nozzle_temperature", "240,240" },
                                 { "nozzle_temperature_initial_layer", "255,255" } });
    const std::vector<PreCoolHit> hits = precool_hits(lines_of(slice(cfg, { 1., 1. })));
    REQUIRE_FALSE(hits.empty());
    for (const PreCoolHit &hit : hits) {
        CHECK(hit.precool == 245);
        // Standby on the first layer: 255 - 150. A later-layer change would be 90 and gets no pre-cool line.
        CHECK((hit.standby == 105 || hit.standby == 0));
    }
}

TEST_CASE("U1 tower pre-cool: travel time after the ram", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "200,200" } });
    const std::string plain = slice(cfg);
    cfg.set_deserialize_strict({ { "filament_ramming_travel_time", "3,3" } });
    const std::string             travel = slice(cfg);
    const std::vector<PreCoolHit> hits   = precool_hits(lines_of(travel));
    REQUIRE_FALSE(hits.empty());
    for (const PreCoolHit &hit : hits) {
        CHECK(hit.travel);
        CHECK(hit.clean_order);
    }
    CHECK(count_of(travel, "; tower pre-cool travel") == hits.size());
    CHECK(count_of(plain, "; tower pre-cool travel") == 0);
}

TEST_CASE("U1 tower pre-cool: a tool without a ram", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" },
                                 { "filament_pre_cooling_temperature", "200,200" },
                                 { "filament_multitool_ramming", "0,0" } });
    SECTION("no travel time: no tower visit, no pre-cool (D5)")
    {
        CHECK(count_of(slice(cfg), "tower pre-cool") == 0);
    }
    SECTION("a travel time sends it to the tower to pre-cool")
    {
        cfg.set_deserialize_strict({ { "filament_ramming_travel_time", "2,2" } });
        const std::vector<PreCoolHit> hits = precool_hits(lines_of(slice(cfg)));
        REQUIRE_FALSE(hits.empty());
        for (const PreCoolHit &hit : hits) {
            CHECK(hit.m400_before);
            CHECK(hit.clean_order);
            CHECK(hit.travel);
        }
    }
}

TEST_CASE("U1 tower pre-cool: needs ooze prevention and its standby (D4, D6)", "[U1TowerPreCool]")
{
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "200,200" } });
    SECTION("ooze prevention off: nothing, and a warning")
    {
        cfg.set_deserialize_strict({ { "ooze_prevention", "0" } });
        std::vector<StringObjectException> warnings;
        CHECK(count_of(slice(cfg, { 1., 1. }, &warnings), "tower pre-cool") == 0);
        bool warned = false;
        for (const StringObjectException &w : warnings)
            if (w.string.find("pre-cooled") != std::string::npos && w.string.find("Ooze prevention") != std::string::npos)
                warned = true;
        CHECK(warned);
    }
    SECTION("prime tower off: a warning")
    {
        cfg.set_deserialize_strict({ { "enable_prime_tower", "0" } });
        std::vector<StringObjectException> warnings;
        CHECK(count_of(slice(cfg, { 1., 1. }, &warnings), "tower pre-cool") == 0);
        bool warned = false;
        for (const StringObjectException &w : warnings)
            if (w.string.find("prime tower") != std::string::npos && w.string.find("pre-cooled") != std::string::npos)
                warned = true;
        CHECK(warned);
    }
    SECTION("no standby target (idle temperature and delta 0): nothing")
    {
        cfg.set_deserialize_strict({ { "standby_temperature_delta", "0" } });
        CHECK(count_of(slice(cfg), "tower pre-cool") == 0);
    }
    SECTION("target 0: nothing, and no warning")
    {
        cfg.set_deserialize_strict({ { "filament_pre_cooling_temperature", "0,0" }, { "ooze_prevention", "0" } });
        std::vector<StringObjectException> warnings;
        CHECK(count_of(slice(cfg, { 1., 1. }, &warnings), "tower pre-cool") == 0);
        for (const StringObjectException &w : warnings)
            CHECK(w.string.find("pre-cooled") == std::string::npos);
    }
}

TEST_CASE("U1 tower pre-cool: a tool that comes back soon keeps its temperature", "[U1TowerPreCool]")
{
    // The longest pre-heat window (120 s; the backtrace needs that much print time before a change to place its line): a
    // tool that comes back inside it has the standby line and the pre-cool line before it removed alike (GCodeProcessor's
    // "; removed M104" replacer matches "M104 ... T<n> ... cooldown"). A pre-cool line that is kept is followed by its
    // standby line, or (window edge between the two) by the tool's pre-heat line: never left as the tool's last word.
    const std::vector<double> heights{ 5., 5. };
    DynamicPrintConfig cfg = u1_petg_config();
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" }, { "filament_pre_cooling_temperature", "200,200" } });
    const size_t written = precool_hits(lines_of(slice(cfg, heights))).size();
    REQUIRE(written > 2);
    cfg.set_deserialize_strict({ { "preheat_time", "120" } });
    const std::string gcode = slice(cfg, heights);
    REQUIRE(count_of(gcode, "; preheat T") > 0);
    REQUIRE(count_of(gcode, "; removed M104") > 0);
    const std::vector<PreCoolHit> kept = precool_hits(lines_of(gcode));
    for (const PreCoolHit &hit : kept) {
        CAPTURE(hit.tool, hit.precool, hit.standby, hit.preheat_next);
        CHECK(hit.clean_order);
        CHECK((hit.standby >= 0 || hit.preheat_next));
    }
    CHECK(kept.size() < written);
}

TEST_CASE("U1 tower pre-cool: not on the multiACE preset (D12)", "[U1TowerPreCool]")
{
    PresetBundle &b = u1_bundle();
    REQUIRE(b.printers.select_preset_by_name("Snapmaker U1 (0.4 nozzle) multiACE", true));
    const DynamicPrintConfig printer = b.printers.get_selected_preset().config;
    CHECK_FALSE(tower_precool_printer(printer, false));
    DynamicPrintConfig cfg = u1_petg_config(); // selects the stock U1 again
    CHECK(tower_precool_printer(cfg, false));
}
