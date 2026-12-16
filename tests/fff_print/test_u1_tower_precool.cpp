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

#include <cctype>
#include <cmath>
#include <memory>
#include <regex>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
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

// The U1 with two filaments of one preset and the prime tower; preheat_time 0 (no pre-heat backtrace, so no "removed
// M104"). Phase 3's computed dwell is left at its defaults (rate 2, cap 15 s).
DynamicPrintConfig u1_config(const char *filament)
{
    PresetBundle &b = u1_bundle();
    REQUIRE(b.printers.select_preset_by_name(U1_PRINTER, true));
    REQUIRE(b.prints.select_preset_by_name(U1_PROCESS, true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    b.filament_presets = { filament };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = std::vector<std::string>(2, filament);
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

// PR 2's cases: tower_precool_max_time 0 turns phase 3's computed dwell off, so they pin PR 2's output (the travel after
// the ram is the filament's travel time only).
DynamicPrintConfig u1_petg_config()
{
    DynamicPrintConfig cfg = u1_config(U1_PETG);
    cfg.set_deserialize_strict({ { "tower_precool_max_time", "0" } });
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

// ---------------------------------------------------------------------------------------------------------------------
// Edge (tower cool phase 3, tests/design_u1_tower_cool_phase3.md sections 5 and 7): after its ram the outgoing tool
// travels over the tower row for min(tower_precool_max_time, (print temperature - P) / hotend_cooling_rate) seconds plus
// the filament's travel time, P being the pre-cool line's temperature; no computed part on the tool's last use (D7).

namespace {

const char *const U1_PLA = "Generic PLA @U1 0.4 nozzle";

// The owner's u1_preheat2 file: two PLA tools at 210, target 190, standby delta -70, preheat_time 20, rate 2, cap 15.
DynamicPrintConfig u1_owner_config()
{
    DynamicPrintConfig cfg = u1_config(U1_PLA);
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" },
                                 { "nozzle_temperature", "210,210" },
                                 { "nozzle_temperature_initial_layer", "210,210" },
                                 { "filament_pre_cooling_temperature", "190,190" },
                                 { "standby_temperature_delta", "-70" },
                                 { "preheat_time", "20" },
                                 { "hotend_cooling_rate", "2" },
                                 { "tower_precool_max_time", "15" } });
    return cfg;
}

double number_after(const std::string &line, char letter, double fallback)
{
    std::smatch      m;
    const std::regex re(std::string(" ") + letter + "(-?[0-9.]+)");
    return std::regex_search(line, m, re) ? std::stod(m[1]) : fallback;
}

// One "; tower pre-cool travel" block: its length in seconds from the moves (distance / feedrate), whether it ends
// where it started (where the ram ended), and its highest feedrate in mm/s.
struct Dwell
{
    double seconds     = 0.;
    bool   round_trip  = false;
    double max_speed   = 0.;
    size_t passes      = 0;
};

Dwell dwell_at(const std::vector<std::string> &lines, size_t comment)
{
    Dwell  d;
    double start_x = std::nan("");
    for (size_t j = comment; j-- > 0;)
        if (lines[j].rfind("G1 ", 0) == 0 && lines[j].find(" X") != std::string::npos) {
            start_x = number_after(lines[j], 'X', std::nan(""));
            break;
        }
    double x = start_x, f = 0.;
    for (size_t j = comment + 1; j < lines.size(); ++j) {
        const std::string &l = lines[j];
        // The post-processor may put a progress, removed or pre-heat line between the moves.
        if (l.empty() || l[0] == ';' || l.rfind("M73", 0) == 0 || l.rfind("M104", 0) == 0)
            continue;
        if (l.rfind("G1 ", 0) != 0 || l.find(" E") != std::string::npos || l.find(" X") == std::string::npos)
            break;
        const double nx = number_after(l, 'X', x);
        f               = number_after(l, 'F', f);
        REQUIRE(f > 0.);
        d.seconds += std::abs(nx - x) / (f / 60.);
        d.max_speed = std::max(d.max_speed, f / 60.);
        x           = nx;
        ++d.passes;
    }
    d.round_trip = d.passes > 0 && d.passes % 2 == 0 && std::abs(x - start_x) < 0.002;
    return d;
}

// A pre-cool line with what follows for its tool up to the next tool selection: its dwell block (or none), and the
// standby line's temperature (-1: removed or none, 0: the tool's last use).
struct DwellHit
{
    int   tool      = -1;
    int   precool   = -1;
    int   standby   = -1;
    bool  has_dwell = false;
    Dwell dwell;
};

std::vector<DwellHit> dwell_hits(const std::vector<std::string> &lines)
{
    std::vector<DwellHit> hits;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!is_precool(lines[i]))
            continue;
        DwellHit hit;
        hit.tool    = value_of(lines[i], 'T');
        hit.precool = value_of(lines[i], 'S');
        for (size_t j = i + 1; j < lines.size(); ++j) {
            const std::string &l = lines[j];
            if (l.rfind("; tower pre-cool travel", 0) == 0 && !hit.has_dwell) {
                hit.has_dwell = true;
                hit.dwell     = dwell_at(lines, j);
            }
            if (l.rfind("M104", 0) == 0 && value_of(l, 'T') == hit.tool && l.find(";cooldown") != std::string::npos) {
                hit.standby = value_of(l, 'S');
                break;
            }
            if (l.size() >= 2 && l[0] == 'T' && std::isdigit((unsigned char) l[1]))
                break;
        }
        hits.push_back(hit);
    }
    return hits;
}

size_t estimated_seconds(const std::string &gcode)
{
    const size_t pos = gcode.rfind("; estimated printing time (normal mode) = ");
    REQUIRE(pos != std::string::npos);
    const std::string rest = gcode.substr(pos, gcode.find('\n', pos) - pos);
    size_t           total = 0;
    std::smatch      m;
    for (const auto &[unit, mult] : std::vector<std::pair<char, size_t>>{ { 'd', 86400 }, { 'h', 3600 }, { 'm', 60 }, { 's', 1 } })
        if (std::regex_search(rest, m, std::regex(std::string("([0-9]+)") + unit + "\\b")))
            total += size_t(std::stoul(m[1])) * mult;
    return total;
}

// The G-code without its config block (which lists hotend_cooling_rate and tower_precool_max_time) and its time stamp.
std::string without_config(const std::string &gcode)
{
    std::string out;
    for (const std::string &l : lines_of(gcode.substr(0, gcode.find("; CONFIG_BLOCK_START"))))
        if (l.rfind("; generated by", 0) != 0)
            out += l + '\n';
    return out;
}

bool has_cap_notice(const std::vector<StringObjectException> &warnings, int filament)
{
    for (const StringObjectException &w : warnings)
        if (w.opt_key == "tower_precool_max_time" && w.string.find("Filament " + std::to_string(filament) + ":") != std::string::npos)
            return true;
    return false;
}

} // namespace

TEST_CASE("U1 tower cool dwell: the owner's file, 10 s after each ram but the last use", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    std::vector<StringObjectException> warnings;
    const std::string                  gcode = slice(cfg, { 1., 1. }, &warnings);
    const std::vector<DwellHit>        hits  = dwell_hits(lines_of(gcode));
    REQUIRE(hits.size() >= 3);
    size_t dwells = 0;
    for (const DwellHit &hit : hits) {
        CAPTURE(hit.tool, hit.precool, hit.standby, hit.dwell.seconds, hit.dwell.passes);
        CHECK(hit.precool == 190); // max(190, 210 - 70): the pre-cool line itself is PR 2's
        if (hit.standby == 0) {
            CHECK_FALSE(hit.has_dwell); // D7: the heater goes off after the change anyway
        } else {
            REQUIRE(hit.has_dwell);
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(10., 0.1));
            CHECK(hit.dwell.round_trip);
            ++dwells;
        }
    }
    CHECK(dwells >= 2);
    CHECK_FALSE(has_cap_notice(warnings, 1));
    CHECK(count_of(gcode, "TEMPERATURE_WAIT") == 0);
}

TEST_CASE("U1 tower cool dwell: the cap, rate 0 and cap 0", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    SECTION("rate 1: 20 s needed, 15 s written, and a notice per filament (D14)")
    {
        cfg.set_deserialize_strict({ { "hotend_cooling_rate", "1" } });
        std::vector<StringObjectException> warnings;
        const std::vector<DwellHit>        hits = dwell_hits(lines_of(slice(cfg, { 1., 1. }, &warnings)));
        size_t                             dwells = 0;
        for (const DwellHit &hit : hits)
            if (hit.standby != 0) {
                REQUIRE(hit.has_dwell);
                CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(15., 0.1));
                ++dwells;
            }
        CHECK(dwells >= 2);
        CHECK(has_cap_notice(warnings, 1));
        CHECK(has_cap_notice(warnings, 2));
    }
    SECTION("cap 0 and rate 0 give the same G-code, with no dwell (PR 2's output)")
    {
        cfg.set_deserialize_strict({ { "tower_precool_max_time", "0" } });
        const std::string cap0 = without_config(slice(cfg));
        cfg.set_deserialize_strict({ { "tower_precool_max_time", "15" }, { "hotend_cooling_rate", "0" } });
        const std::string rate0 = without_config(slice(cfg));
        CHECK(count_of(cap0, "; tower pre-cool travel") == 0);
        CHECK(count_of(cap0, "tower pre-cool") > 0);
        CHECK(cap0 == rate0);
    }
}

TEST_CASE("U1 tower cool dwell: the filament's travel time adds on top (D4)", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    cfg.set_deserialize_strict({ { "filament_ramming_travel_time", "3,3" } });
    const std::vector<DwellHit> hits = dwell_hits(lines_of(slice(cfg)));
    size_t                      both = 0, last = 0;
    for (const DwellHit &hit : hits) {
        CAPTURE(hit.tool, hit.standby);
        REQUIRE(hit.has_dwell);
        if (hit.standby == 0) {
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(3., 0.1));
            ++last;
        } else {
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(13., 0.1));
            ++both;
        }
    }
    CHECK(both >= 2);
    CHECK(last >= 1);
}

TEST_CASE("U1 tower cool dwell: P is the pre-cool line's temperature, standby clamp included", "[U1TowerCoolDwell]")
{
    // PETG at 250 on every layer, standby 250 - 150 = 100, rate 10, cap 30.
    DynamicPrintConfig cfg = u1_config(U1_PETG);
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" },
                                 { "nozzle_temperature", "250,250" },
                                 { "nozzle_temperature_initial_layer", "250,250" },
                                 { "standby_temperature_delta", "-150" },
                                 { "hotend_cooling_rate", "10" },
                                 { "tower_precool_max_time", "30" } });
    for (const auto &[target, p, seconds] : std::vector<std::tuple<int, int, double>>{ { 200, 200, 5. }, { 80, 100, 15. } }) {
        DYNAMIC_SECTION("target " << target)
        {
            cfg.set_deserialize_strict({ { "filament_pre_cooling_temperature", std::to_string(target) + "," + std::to_string(target) } });
            CHECK(WipeTower2::tower_precool_temperature(250, target, 0, -150) == p);
            {
                PrintConfig pc;
                pc.apply(cfg, true);
                CHECK_THAT(WipeTower2::tower_precool_dwell(pc, 0, 250), Catch::Matchers::WithinAbs(seconds, 1e-4));
            }
            const std::vector<DwellHit> hits = dwell_hits(lines_of(slice(cfg)));
            size_t                      dwells = 0;
            for (const DwellHit &hit : hits) {
                CAPTURE(hit.tool, hit.precool, hit.standby);
                if (hit.standby == 0)
                    continue;
                CHECK(hit.precool == p); // the tower's P agrees with OozePrevention::tower_precool()
                REQUIRE(hit.has_dwell);
                CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(seconds, 0.1));
                ++dwells;
            }
            CHECK(dwells >= 2);
        }
    }
    SECTION("an idle temperature is the standby")
    {
        CHECK(WipeTower2::tower_precool_temperature(250, 80, 120, -150) == 120);
        CHECK(WipeTower2::tower_precool_temperature(250, 0, 120, -150) == 0);
        CHECK(WipeTower2::tower_precool_dwell(250, 260, 2.f, 15.f) == 0.f);
        float needed = 0.f;
        CHECK(WipeTower2::tower_precool_dwell(250, 200, 2.f, 15.f, &needed) == 15.f);
        CHECK(needed == 25.f);
    }
}

TEST_CASE("U1 tower cool dwell: first layer temperature and travel speed", "[U1TowerCoolDwell]")
{
    // 255 on the first layer, 240 above, target 230, rate 1: 25 s on the first layer, 10 s above. The first layer's
    // travel speed (5 mm/s here) limits the first-layer shuttle.
    DynamicPrintConfig cfg = u1_config(U1_PETG);
    cfg.set_deserialize_strict({ { "enable_pre_heating", "1" },
                                 { "filament_pre_cooling_temperature", "230,230" },
                                 { "nozzle_temperature", "240,240" },
                                 { "nozzle_temperature_initial_layer", "255,255" },
                                 { "hotend_cooling_rate", "1" },
                                 { "tower_precool_max_time", "100" },
                                 { "initial_layer_travel_speed", "5" } });
    const std::vector<DwellHit> hits = dwell_hits(lines_of(slice(cfg, { 1., 1. })));
    size_t                      first = 0, later = 0;
    for (const DwellHit &hit : hits) {
        CAPTURE(hit.tool, hit.standby, hit.dwell.seconds, hit.dwell.max_speed);
        if (hit.standby == 0)
            continue;
        REQUIRE(hit.has_dwell);
        if (hit.standby == 105) { // 255 - 150: a first-layer change
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(25., 0.15));
            CHECK(hit.dwell.max_speed <= 5.01);
            ++first;
        } else {
            CHECK(hit.standby == 90);
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(10., 0.1));
            ++later;
        }
    }
    CHECK(first >= 1);
    CHECK(later >= 1);
}

TEST_CASE("U1 tower cool dwell: the last use gets no computed dwell (D7)", "[U1TowerCoolDwell]")
{
    // Filament 1 stops after 1 mm, filament 2 goes on to 2 mm. Every change that ends in S0 has no dwell, every other
    // change has one: the tower's plan and ooze prevention's last-use agree.
    DynamicPrintConfig cfg = u1_owner_config();
    cfg.set_deserialize_strict({ { "preheat_time", "0" } });
    const std::vector<DwellHit> hits = dwell_hits(lines_of(slice(cfg, { 1., 2. })));
    bool last_use = false;
    for (const DwellHit &hit : hits) {
        CAPTURE(hit.tool, hit.standby);
        CHECK(hit.standby >= 0);
        CHECK(hit.has_dwell == (hit.standby != 0));
        if (hit.tool == 0 && hit.standby == 0)
            last_use = true;
    }
    CHECK(last_use);
}

TEST_CASE("U1 tower cool dwell: a tool without a ram visits the tower for its dwell", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    cfg.set_deserialize_strict({ { "filament_multitool_ramming", "0,0" }, { "preheat_time", "0" } });
    const std::vector<std::string> lines = lines_of(slice(cfg));
    const std::vector<PreCoolHit>  pc    = precool_hits(lines);
    REQUIRE_FALSE(pc.empty());
    for (const PreCoolHit &hit : pc) {
        CHECK(hit.m400_before);
        CHECK(hit.clean_order);
    }
    size_t dwells = 0;
    for (const DwellHit &hit : dwell_hits(lines))
        if (hit.standby != 0) {
            REQUIRE(hit.has_dwell);
            CHECK_THAT(hit.dwell.seconds, Catch::Matchers::WithinAbs(10., 0.1));
            ++dwells;
        }
    CHECK(dwells >= 1);
}

TEST_CASE("U1 tower cool dwell: the time estimate grows by the dwells", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    cfg.set_deserialize_strict({ { "tower_precool_max_time", "0" } });
    const std::string plain = slice(cfg, { 2., 2. });
    cfg.set_deserialize_strict({ { "tower_precool_max_time", "15" } });
    const std::string dwell = slice(cfg, { 2., 2. });
    size_t            n     = 0;
    for (const DwellHit &hit : dwell_hits(lines_of(dwell)))
        if (hit.has_dwell)
            ++n;
    REQUIRE(n >= 4);
    const double grown    = double(estimated_seconds(dwell)) - double(estimated_seconds(plain));
    const double expected = 10. * double(n);
    CAPTURE(n, grown, expected);
    CHECK_THAT(grown, Catch::Matchers::WithinAbs(expected, 2. + 0.03 * expected));
}

TEST_CASE("U1 tower cool dwell: none without the tower pre-cool", "[U1TowerCoolDwell]")
{
    DynamicPrintConfig cfg = u1_owner_config();
    SECTION("ooze prevention off")
    {
        cfg.set_deserialize_strict({ { "ooze_prevention", "0" } });
        CHECK(count_of(slice(cfg), "tower pre-cool") == 0);
    }
    SECTION("switch off")
    {
        cfg.set_deserialize_strict({ { "enable_pre_heating", "0" } });
        CHECK(count_of(slice(cfg), "tower pre-cool") == 0);
    }
    SECTION("Type 1 tower")
    {
        cfg.set_deserialize_strict({ { "wipe_tower_type", "type1" } });
        CHECK(count_of(slice(cfg), "tower pre-cool") == 0);
    }
    SECTION("no target")
    {
        cfg.set_deserialize_strict({ { "filament_pre_cooling_temperature", "0,0" } });
        std::vector<StringObjectException> warnings;
        CHECK(count_of(slice(cfg, { 1., 1. }, &warnings), "tower pre-cool") == 0);
        CHECK_FALSE(has_cap_notice(warnings, 1));
    }
}

TEST_CASE("U1 tower cool dwell: a tool that comes back soon (A-B-A)", "[U1TowerCoolDwell][slow]")
{
    // Tool A (T0) cools 30 s on the tower (rate 0.5, 20 C, cap 30); tool B (T1) has no target, so A's absence is the rest of
    // its change, B's purge and B's printing. Over a sweep of preheat_time the quick-return replacer's window (that long
    // before A's next T0) reaches neither of A's lines, only its standby line, or both. Whatever it reaches:
    //  - the pre-cool line is never removed while the standby line after it stays;
    //  - only the standby removed: the pre-heat line for A follows the pre-cool line (A dips, then heats back);
    //  - both removed: A stays at print temperature (the dwell is only lost time, D6);
    //  - nothing waits on A's temperature (no M109 T0 between its pre-cool and the T1, no TEMPERATURE_WAIT).
    DynamicPrintConfig cfg = u1_owner_config();
    cfg.set_deserialize_strict({ { "filament_pre_cooling_temperature", "190,0" },
                                 { "hotend_cooling_rate", "0.5" },
                                 { "tower_precool_max_time", "30" } });
    size_t only_standby = 0, both = 0;
    for (int preheat = 10; preheat <= 120; preheat += 10) {
        // A plain loop, not sections: the outcome counters below add up over the whole sweep.
        {
            cfg.set_deserialize_strict({ { "preheat_time", std::to_string(preheat) } });
            const std::string              gcode = slice(cfg, { 1., 1. });
            const std::vector<std::string> lines = lines_of(gcode);
            CHECK(count_of(gcode, "TEMPERATURE_WAIT") == 0);
            for (size_t i = 0; i < lines.size(); ++i) {
                if (lines[i].rfind("; tower pre-cool travel", 0) != 0)
                    continue;
                // Back to the change's start for A's pre-cool line, forward to T1 for its standby line.
                int    precool    = -1; // 1 kept, 0 removed
                size_t precool_at = i;
                for (size_t j = i; j-- > 0 && lines[j].find("CP TOOLCHANGE START") == std::string::npos;) {
                    if (is_precool(lines[j]) || lines[j].rfind("; removed M104", 0) == 0) {
                        precool    = is_precool(lines[j]) ? 1 : 0;
                        precool_at = j;
                        break;
                    }
                }
                int  standby = -1; // 1 kept, 0 removed
                bool preheat_after = false, waits = false, last_use = false;
                for (size_t j = precool_at + 1; j < lines.size() && !(lines[j] == "T1" || lines[j].rfind("T1 ", 0) == 0); ++j) {
                    const std::string &l = lines[j];
                    if (l.rfind("; removed M104", 0) == 0)
                        standby = 0;
                    else if (l.rfind("M104", 0) == 0 && value_of(l, 'T') == 0 && l.find(";cooldown") != std::string::npos) {
                        standby  = 1;
                        last_use = value_of(l, 'S') == 0;
                    } else if (l.rfind("M104", 0) == 0 && value_of(l, 'T') == 0 && l.find("; preheat T0") != std::string::npos)
                        preheat_after = true;
                    else if (l.rfind("M109", 0) == 0 && value_of(l, 'T') == 0)
                        waits = true;
                }
                CAPTURE(preheat, i, precool, standby, preheat_after);
                REQUIRE(precool >= 0);
                REQUIRE(standby >= 0);
                CHECK_FALSE(waits);
                CHECK_FALSE(last_use); // D7: no dwell block on A's last use
                CHECK_FALSE((precool == 0 && standby == 1));
                if (precool == 1 && standby == 0) {
                    CHECK(preheat_after);
                    ++only_standby;
                }
                if (precool == 0 && standby == 0)
                    ++both;
            }
        }
    }
    // Over the sweep both quick-return outcomes happen at least once.
    CHECK(only_standby > 0);
    CHECK(both > 0);
}
