// Edge: flush into the prime tower instead of the purge chute (flush_into_prime_tower), PR 1: the X1 / P1 family; PR 3: the H2S.
// Design: tests/design_tower_only_flush.md. The tower purges prime + flush per change (D2); the chute keeps only what the
// tower does not lay, so a change is never under-purged; the setting changes nothing on any other printer.
#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

PresetBundle &tower_flush_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("towerflush_%%%%-%%%%");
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
    const char *printer;
    const char *process;
    const char *filament;
};

const Machine X1C{ "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C" };
const Machine A1{ "Bambu Lab A1 0.4 nozzle", "0.20mm Standard @BBL A1", "Bambu PLA Basic @BBL A1" };
const Machine A1M{ "Bambu Lab A1 mini 0.4 nozzle", "0.20mm Standard @BBL A1M", "Bambu PLA Basic @BBL A1M" };
const Machine H2S{ "Bambu Lab H2S 0.4 nozzle", "0.20mm Standard @BBL H2S", "Bambu PLA Basic @BBL H2S" };
const Machine P2S{ "Bambu Lab P2S 0.4 nozzle", "0.20mm Standard @BBL P2S", "Bambu PLA Basic @BBL P2S" };
const Machine H2D{ "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D" };

const double MULTIPLIER = 0.5;

// The first line of the X1 / P1 change template's first flush block ({if flush_length_1 > 1}).
const char *FLUSH_BLOCK = "; always use highest temperature to flush";

// A distinct flush for every pair, so a mix-up shows.
double matrix_volume(size_t from, size_t to) { return from == to ? 0. : 100. + 10. * double(from) + 5. * double(to); }

std::string flush_matrix(size_t n)
{
    std::ostringstream ss;
    for (size_t from = 0; from < n; ++from)
        for (size_t to = 0; to < n; ++to)
            ss << (from == 0 && to == 0 ? "" : ",") << matrix_volume(from, to);
    return ss.str();
}

DynamicPrintConfig machine_config(const Machine &m, size_t filaments, bool flush_into_tower)
{
    PresetBundle &b = tower_flush_bundle();
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043", "#E0D019" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", 160. },
        { "wipe_tower_y", 20. },
        { "wipe_tower_rotation_angle", 0 },
        { "prime_tower_width", 60 },
        { "wipe_tower_wall_type", "rectangle" },
        { "flush_volumes_matrix", flush_matrix(filaments) },
        { "flush_multiplier", MULTIPLIER },
        { "flush_into_infill", "0" },
        { "flush_into_objects", "0" },
        { "flush_into_support", "0" },
        { "gcode_comments", 0 },
        { "flush_into_prime_tower", flush_into_tower ? "1" : "0" },
    });
    return cfg;
}

// One 20 x 20 x 2 mm cube per filament: every layer prints every filament.
std::string slice(Print &print, Model &model, const DynamicPrintConfig &cfg, size_t filaments)
{
    for (size_t i = 0; i < filaments; ++i) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.1f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("extruder", int(i + 1));
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(130. + 30. * double(i % 3), 140. + 30. * double(i / 3), 0.));
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

size_t count_of(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

// G-code lines that are exactly `line_text` (the config block quotes the templates on one line, which does not count).
size_t lines_equal_to(const std::string &gcode, const std::string &line_text)
{
    std::istringstream ss(gcode);
    size_t             n = 0;
    for (std::string line; std::getline(ss, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == line_text)
            ++n;
    }
    return n;
}

// mm of filament the tower's purge rows extrude (relative E, between "; CP TOOLCHANGE WIPE" and the wipe tower end tag).
double purge_filament_length(const std::string &gcode)
{
    const std::string end_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End);
    std::istringstream ss(gcode);
    bool               in_purge = false;
    double             e        = 0.;
    for (std::string line; std::getline(ss, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("; CP TOOLCHANGE WIPE", 0) == 0) {
            in_purge = true;
            continue;
        }
        if (line.rfind(end_tag, 0) == 0)
            in_purge = false;
        if (!in_purge || line.size() < 2 || line[0] != 'G' || (line[1] != '1' && line[1] != '2' && line[1] != '3'))
            continue;
        if (const size_t pos = line.find(" E"); pos != std::string::npos)
            e += std::stod(line.substr(pos + 2));
    }
    return e;
}

double filament_area(const PrintConfig &config, size_t filament)
{
    return M_PI / 4. * std::pow(config.filament_diameter.get_at(filament), 2);
}

// The flush the planner hands on for a pair: the matrix times the multiplier, less what the change's grab extrudes.
double expected_flush(const PrintConfig &config, size_t from, size_t to)
{
    double volume = matrix_volume(from, to) * MULTIPLIER;
    if (to < config.filament_map.values.size()) {
        const int extruder = config.filament_map.get_at(to) - 1;
        if (extruder >= 0 && size_t(extruder) < config.grab_length.values.size())
            volume = std::max(0., volume - config.grab_length.get_at(size_t(extruder)) * 2.4);
    }
    return volume;
}

struct ChangeCheck
{
    size_t changes        = 0;
    size_t chute_flushes  = 0; // changes with a chute purge left
    double tower_volume   = 0.;
    double chute_volume   = 0.;
};

// Every tool change of the plate tower: what it laid on the tower plus what it left at the chute.
ChangeCheck check_changes(const Print &print, bool flush_into_tower)
{
    const PrintConfig &config = print.config();
    ChangeCheck        out;
    for (const auto &layer : print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer) {
            if (tcr.initial_tool < 0 || tcr.new_tool < 0 || tcr.initial_tool == tcr.new_tool)
                continue;
            const size_t from  = size_t(tcr.initial_tool), to = size_t(tcr.new_tool);
            const double laid  = purge_filament_length(tcr.gcode) * filament_area(config, to);
            const double prime = WipeTower::bambu_prime_volume(config, unsigned(to), false);
            const double flush = expected_flush(config, from, to);
            INFO("change " << from << " -> " << to << " laid " << laid << " chute " << tcr.purge_volume << " prime " << prime
                           << " flush " << flush);
            if (flush_into_tower) {
                // Never under-purged: the tower and the chute together purge at least prime + flush.
                CHECK(laid + double(tcr.purge_volume) >= prime + flush - 1.);
                CHECK(laid >= prime + flush - 1.);
            } else {
                // Today: the tower primes, the chute flushes.
                CHECK_THAT(double(tcr.purge_volume), WithinAbs(flush, 0.01));
                CHECK(laid < prime + 0.5 * flush);
            }
            ++out.changes;
            if (tcr.purge_volume > 0.f)
                ++out.chute_flushes;
            out.tower_volume += laid;
            out.chute_volume += tcr.purge_volume;
        }
    return out;
}

// The G-code without the lines naming the setting (the config block) and with the object label ids (from the model's
// global object counter, so different for every slice of a new model) masked, for an identity check.
std::string without_setting_lines(const std::string &gcode)
{
    std::istringstream ss(gcode);
    std::string        out;
    for (std::string line; std::getline(ss, line);) {
        if (line.find("flush_into_prime_tower") != std::string::npos || line.rfind("; generated by", 0) == 0)
            continue;
        if (const size_t pos = line.find("label id: "); pos != std::string::npos)
            line = line.substr(0, pos) + "label id: #";
        out += line + "\n";
    }
    return out;
}

} // namespace

TEST_CASE("Tower-only flush: the chute keeps the part of the flush the tower did not lay", "[TowerOnlyFlush]")
{
    // Laid in full, or more: nothing left.
    CHECK(WipeTower::chute_flush_remainder(45.f, 300.f, 345.f) == 0.f);
    CHECK(WipeTower::chute_flush_remainder(45.f, 300.f, 400.f) == 0.f);
    // Short by less than a cubic millimetre: float noise, not a flush (GCode would raise it to 100 mm3).
    CHECK(WipeTower::chute_flush_remainder(45.f, 300.f, 344.5f) == 0.f);
    // Short: the shortfall goes to the chute.
    CHECK_THAT(double(WipeTower::chute_flush_remainder(45.f, 300.f, 200.f)), WithinAbs(145., 1e-4));
    // Nothing (or only part of the prime) laid: the whole flush, never more.
    CHECK_THAT(double(WipeTower::chute_flush_remainder(45.f, 300.f, 0.f)), WithinAbs(300., 1e-4));
    CHECK_THAT(double(WipeTower::chute_flush_remainder(45.f, 300.f, 30.f)), WithinAbs(300., 1e-4));
    // No flush moved: nothing.
    CHECK(WipeTower::chute_flush_remainder(45.f, 0.f, 0.f) == 0.f);
}

TEST_CASE("Tower-only flush: only the X1 / P1 / A1 printers and the H2S are supported", "[TowerOnlyFlush]")
{
    for (const char *model : { "Bambu Lab X1", "Bambu Lab X1 Carbon", "Bambu Lab X1E", "Bambu Lab P1P", "Bambu Lab P1S" }) {
        CHECK(flush_into_prime_tower_supported(model));
        CHECK_FALSE(flush_into_prime_tower_experimental(model));
    }
    // PR 3: the H2S, experimental (firmware flush M620.10 ... L[flush_length], sent as L0).
    CHECK(flush_into_prime_tower_supported("Bambu Lab H2S"));
    CHECK(flush_into_prime_tower_experimental("Bambu Lab H2S"));
    // PR 2: the A1 and A1 mini, experimental (slicer G-code flush, plus M620.10 A1 ... L[flush_length] to the firmware).
    for (const char *model : { "Bambu Lab A1", "Bambu Lab A1 mini" }) {
        CHECK(flush_into_prime_tower_supported(model));
        CHECK(flush_into_prime_tower_experimental(model));
    }
    for (const char *model : { "Bambu Lab H2D", "Bambu Lab H2D Pro", "Bambu Lab H2C", "Bambu Lab P2S",
                               "Bambu Lab X2D", "Bambu Lab H3C", "Bambu Lab X1 Carbon Pro", "Snapmaker U1", "" }) {
        CHECK_FALSE(flush_into_prime_tower_supported(model));
        CHECK_FALSE(flush_into_prime_tower_experimental(model));
    }
    DynamicPrintConfig cfg;
    cfg.set_key_value("printer_model", new ConfigOptionString("Bambu Lab X1 Carbon"));
    CHECK_FALSE(flush_into_prime_tower_active(cfg));
    cfg.set_key_value("flush_into_prime_tower", new ConfigOptionBool(false));
    CHECK_FALSE(flush_into_prime_tower_active(cfg));
    cfg.set_key_value("flush_into_prime_tower", new ConfigOptionBool(true));
    CHECK(flush_into_prime_tower_active(cfg));
    cfg.set_key_value("printer_model", new ConfigOptionString("Bambu Lab P2S"));
    CHECK_FALSE(flush_into_prime_tower_active(cfg));
}

TEST_CASE("Tower-only flush: a planned change purges prime + flush on the tower and nothing at the chute", "[TowerOnlyFlush]")
{
    DynamicPrintConfig cfg = machine_config(X1C, 2, true);
    PrintConfig        config;
    config.apply(cfg, true);
    const std::vector<std::vector<float>> fallback{ { 0.f, 120.f }, { 130.f, 0.f } };

    auto planned_tower = [&](bool flush_mode) {
        auto tower = std::make_unique<WipeTower>(config, 0, Vec3d::Zero(), 45.f, 0, 0.4f);
        tower->set_extruder(0, config);
        tower->set_extruder(1, config);
        if (flush_mode)
            tower->set_flush_into_tower(fallback);
        for (int layer = 0; layer < 2; ++layer) {
            const float        z    = 0.2f * float(layer + 1);
            const unsigned int from = unsigned(layer % 2), to = 1 - from;
            tower->plan_toolchange(z, 0.2f, from, from);
            if (flush_mode)
                tower->plan_toolchange_flush(z, 0.2f, from, to, 45.f, fallback[from][to], WipeTower::NozzleChangePlan());
            else
                tower->plan_toolchange(z, 0.2f, from, to, 45.f, fallback[from][to]);
        }
        return tower;
    };

    for (const bool flush_mode : { false, true }) {
        INFO((flush_mode ? "flush into the tower" : "today"));
        std::unique_ptr<WipeTower>                             tower = planned_tower(flush_mode);
        std::vector<std::vector<WipeTower::ToolChangeResult>> result;
        tower->generate(result);
        size_t changes = 0;
        for (const auto &layer : result)
            for (const WipeTower::ToolChangeResult &tcr : layer) {
                if (tcr.initial_tool < 0 || tcr.new_tool < 0 || tcr.initial_tool == tcr.new_tool)
                    continue;
                const float  flush = fallback[size_t(tcr.initial_tool)][size_t(tcr.new_tool)];
                const double laid  = purge_filament_length(tcr.gcode) * filament_area(config, size_t(tcr.new_tool));
                INFO("change " << tcr.initial_tool << " -> " << tcr.new_tool << " laid " << laid);
                if (flush_mode) {
                    CHECK(tcr.purge_volume == 0.f);
                    CHECK(laid >= 45. + double(flush) - 1.);
                } else {
                    CHECK_THAT(double(tcr.purge_volume), WithinAbs(double(flush), 1e-4));
                    CHECK(laid < 45. + 0.5 * double(flush));
                }
                ++changes;
            }
        CHECK(changes == 2);

        // A change the tower never planned (filament 1 on the last layer, which only changes to 0): today it purges
        // nothing anywhere; with the flush on the tower the chute keeps the whole flush.
        tower->set_layer(0.4f, 0.2f, 0, false, true);
        const WipeTower::ToolChangeResult unplanned = tower->tool_change(1);
        if (flush_mode)
            CHECK_THAT(double(unplanned.purge_volume), WithinAbs(double(fallback[0][1]), 1e-4));
        else
            CHECK(unplanned.purge_volume == 0.f);
    }
}

TEST_CASE("Tower-only flush: X1C moves the flush from the chute to the tower", "[TowerOnlyFlush][GCode]")
{
    const size_t filaments = GENERATE(size_t(2), size_t(4));
    DYNAMIC_SECTION(filaments << " filaments")
    {
        Print             off_print, on_print;
        Model             off_model, on_model;
        const std::string off = slice(off_print, off_model, machine_config(X1C, filaments, false), filaments);
        const std::string on  = slice(on_print, on_model, machine_config(X1C, filaments, true), filaments);

        const ChangeCheck before = check_changes(off_print, false);
        const ChangeCheck after  = check_changes(on_print, true);
        REQUIRE(before.changes > 0);
        CHECK(after.changes == before.changes);
        // Every change fits on the tower here: the change G-code's flush blocks are gone.
        CHECK(after.chute_flushes == 0);
        // The X1C template's flush blocks ({if flush_length_N > 1}) start with this line; its unconditional "; FLUSH_START"
        // spillage block (M109 + G1 E2) stays at every change.
        CHECK(lines_equal_to(off, FLUSH_BLOCK) > 0);
        CHECK(lines_equal_to(on, FLUSH_BLOCK) == 0);
        CHECK(lines_equal_to(on, "; FLUSH_START") < lines_equal_to(off, "; FLUSH_START"));
        CHECK(after.tower_volume > before.tower_volume + 0.9 * before.chute_volume);
        // The bigger purge makes a deeper tower.
        CHECK(on_print.wipe_tower_data().depth > off_print.wipe_tower_data().depth + 1.f);
        // The cut and load stay at the chute.
        CHECK(count_of(on, "M620 S") == count_of(off, "M620 S"));
    }
}

TEST_CASE("Tower-only flush: the setting changes nothing on a printer outside the supported ones", "[TowerOnlyFlush][GCode]")
{
    Print             off_print, on_print;
    Model             off_model, on_model;
    const std::string off = slice(off_print, off_model, machine_config(P2S, 2, false), 2);
    const std::string on  = slice(on_print, on_model, machine_config(P2S, 2, true), 2);
    REQUIRE(count_of(off, "; CP TOOLCHANGE WIPE") > 0);
    CHECK(on.find("; flush_into_prime_tower = 1") != std::string::npos);
    CHECK(without_setting_lines(on) == without_setting_lines(off));
}

TEST_CASE("Tower-only flush: the setting off leaves the X1C G-code as it was", "[TowerOnlyFlush][GCode]")
{
    // The default is off, and off is the code path main runs: the same G-code with the key absent and with it off.
    DynamicPrintConfig absent = machine_config(X1C, 2, false);
    absent.erase("flush_into_prime_tower");
    Print             a_print, b_print;
    Model             a_model, b_model;
    const std::string a = slice(a_print, a_model, absent, 2);
    const std::string b = slice(b_print, b_model, machine_config(X1C, 2, false), 2);
    CHECK(without_setting_lines(a) == without_setting_lines(b));
    CHECK(lines_equal_to(b, FLUSH_BLOCK) > 0);
}

TEST_CASE("Tower-only flush: the tower estimate grows with the flush", "[TowerOnlyFlush]")
{
    const std::vector<unsigned int> filaments{ 0, 1, 2, 3 };
    const DynamicPrintConfig        off = machine_config(X1C, 4, false);
    const DynamicPrintConfig        on  = machine_config(X1C, 4, true);
    const WipeTowerFootprint        a   = estimate_wipe_tower_footprint(off, WipeTowerType::Type1, filaments, 0.2, 20.);
    const WipeTowerFootprint        b   = estimate_wipe_tower_footprint(on, WipeTowerType::Type1, filaments, 0.2, 20.);
    INFO("off " << a.width << " x " << a.depth << ", on " << b.width << " x " << b.depth);
    CHECK(b.width * b.depth > a.width * a.depth * 1.5);
    // A copy's own tower (per-object prime towers) keeps the chute, so its estimate does not grow.
    const WipeTowerFootprint copy = estimate_wipe_tower_footprint(on, WipeTowerType::Type1, filaments, 0.2, 20., false);
    CHECK_THAT(copy.width * copy.depth, WithinAbs(a.width * a.depth, 1e-6));
    // Nor on a printer outside the supported ones.
    const WipeTowerFootprint p2s_off = estimate_wipe_tower_footprint(machine_config(P2S, 4, false), WipeTowerType::Type1, filaments, 0.2, 20.);
    const WipeTowerFootprint p2s_on  = estimate_wipe_tower_footprint(machine_config(P2S, 4, true), WipeTowerType::Type1, filaments, 0.2, 20.);
    CHECK_THAT(p2s_on.width * p2s_on.depth, WithinAbs(p2s_off.width * p2s_off.depth, 1e-6));
}

// ---- PR 3: the H2S (experimental). Its flush is the firmware's: the change template sends M620.10 A0 / A1 ... L[flush_length]
// (mm of filament). With the flush on the tower the template is unchanged and L is the chute remainder: L0 for a change the
// tower took in full.

namespace {

// The L argument of every rendered "M620.10 A<axis> ... L<len> ..." line, in G-code order. The start G-code's M620.10 lines
// carry no L and are skipped.
std::vector<double> m620_10_lengths(const std::string &gcode, char axis)
{
    const std::string  prefix = std::string("M620.10 A") + axis + " ";
    std::istringstream ss(gcode);
    std::vector<double> out;
    for (std::string line; std::getline(ss, line);) {
        if (line.rfind(prefix, 0) != 0)
            continue;
        const size_t pos = line.find(" L");
        if (pos == std::string::npos)
            continue;
        out.push_back(std::stod(line.substr(pos + 2)));
    }
    return out;
}

// The real changes of the plate tower in print order, as (new filament, chute purge volume).
std::vector<std::pair<size_t, float>> tower_changes(const Print &print)
{
    std::vector<std::pair<size_t, float>> out;
    for (const auto &layer : print.wipe_tower_data().tool_changes)
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (tcr.initial_tool >= 0 && tcr.new_tool >= 0 && tcr.initial_tool != tcr.new_tool)
                out.emplace_back(size_t(tcr.new_tool), tcr.purge_volume);
    return out;
}

// The L GCode::append_tcr hands the template for a chute purge: 0 stays 0, anything else is raised to the 100 mm3 minimum
// (g_min_purge_volume) and turned into mm of filament.
double expected_flush_length(const PrintConfig &config, size_t filament, float purge_volume)
{
    if (purge_volume < EPSILON)
        return 0.;
    return std::max(double(purge_volume), 100.) / filament_area(config, filament);
}

struct FlushLengths
{
    std::vector<double> leading; // the change template's runs before the tower's first change (the first filament's load)
    std::vector<double> changes; // one per tower change, in order
};

// Every tower change's M620.10 A0 and A1 lines carry the L that change's chute purge gives. The template also runs once for
// the first filament's load, before any tower change: those leading lines are returned, not checked here.
FlushLengths check_flush_lengths(const Print &print, const std::string &gcode)
{
    const std::vector<std::pair<size_t, float>> changes = tower_changes(print);
    const std::vector<double>                   a0      = m620_10_lengths(gcode, '0');
    const std::vector<double>                   a1      = m620_10_lengths(gcode, '1');
    REQUIRE(!changes.empty());
    REQUIRE(a1.size() >= changes.size());
    REQUIRE(a1.size() <= changes.size() + 1);
    REQUIRE(a0.size() == a1.size());
    const size_t lead = a1.size() - changes.size();
    FlushLengths out;
    out.leading.assign(a1.begin(), a1.begin() + lead);
    out.changes.assign(a1.begin() + lead, a1.end());
    for (size_t i = 0; i < changes.size(); ++i) {
        const double expected = expected_flush_length(print.config(), changes[i].first, changes[i].second);
        INFO("change " << i << " to filament " << changes[i].first << " chute purge " << changes[i].second << " mm3");
        CHECK_THAT(a1[lead + i], WithinAbs(expected, 0.01));
        CHECK_THAT(a0[lead + i], WithinAbs(expected, 0.01));
    }
    return out;
}

} // namespace

TEST_CASE("Tower-only flush: H2S sends the firmware flush as L0 and purges on the tower", "[TowerOnlyFlush][GCode]")
{
    const size_t filaments = GENERATE(size_t(2), size_t(4));
    DYNAMIC_SECTION(filaments << " filaments")
    {
        Print             off_print, on_print;
        Model             off_model, on_model;
        const std::string off = slice(off_print, off_model, machine_config(H2S, filaments, false), filaments);
        const std::string on  = slice(on_print, on_model, machine_config(H2S, filaments, true), filaments);

        // Today: the tower primes, the chute (firmware) flushes; the setting on: never under-purged, tower >= prime + flush.
        const ChangeCheck before = check_changes(off_print, false);
        const ChangeCheck after  = check_changes(on_print, true);
        REQUIRE(before.changes > 0);
        CHECK(after.changes == before.changes);
        CHECK(after.tower_volume > before.tower_volume + 0.9 * before.chute_volume);
        CHECK(on_print.wipe_tower_data().depth > off_print.wipe_tower_data().depth + 1.f);

        // L per change: the whole flush today; the remainder with the setting on (L0 where the tower took the flush).
        const FlushLengths off_l = check_flush_lengths(off_print, off);
        const FlushLengths on_l  = check_flush_lengths(on_print, on);
        CHECK(before.chute_flushes == before.changes);
        // Every change fits on the tower here: all L0.
        CHECK(after.chute_flushes == 0);
        for (const double l : on_l.changes)
            CHECK(l == 0.);
        for (const double l : off_l.changes)
            CHECK(l > 0.);
        // The first filament's load is not a tower change: the setting leaves it alone.
        CHECK(on_l.leading == off_l.leading);
        // The time estimate's flush sync goes to 0 with it.
        CHECK(count_of(on, "SYNC T0") >= after.changes);

        // Every other step of the change macro stays: the cut, the load, cooling before the tower, the calibration.
        for (const char *step : { "M620 S", "M620.11 ", "M620.15 ", "M621 S", "M983.3 ", "M1002 set_filament_type:" }) {
            INFO(step);
            CHECK(count_of(on, step) == count_of(off, step));
        }
    }
}

TEST_CASE("Tower-only flush: the setting changes nothing on the P2S and H2D", "[TowerOnlyFlush][GCode]")
{
    for (const Machine *m : { &P2S, &H2D }) {
        INFO(m->printer);
        Print             off_print, on_print;
        Model             off_model, on_model;
        const std::string off = slice(off_print, off_model, machine_config(*m, 2, false), 2);
        const std::string on  = slice(on_print, on_model, machine_config(*m, 2, true), 2);
        REQUIRE(count_of(off, "; CP TOOLCHANGE WIPE") > 0);
        CHECK(on.find("; flush_into_prime_tower = 1") != std::string::npos);
        CHECK(without_setting_lines(on) == without_setting_lines(off));
    }
}

TEST_CASE("Tower-only flush: the setting off leaves the H2S G-code as it was", "[TowerOnlyFlush][GCode]")
{
    DynamicPrintConfig absent = machine_config(H2S, 2, false);
    absent.erase("flush_into_prime_tower");
    Print             a_print, b_print;
    Model             a_model, b_model;
    const std::string a = slice(a_print, a_model, absent, 2);
    const std::string b = slice(b_print, b_model, machine_config(H2S, 2, false), 2);
    CHECK(without_setting_lines(a) == without_setting_lines(b));
}

TEST_CASE("Tower-only flush: the H2S tower estimate grows with the flush", "[TowerOnlyFlush]")
{
    const std::vector<unsigned int> filaments{ 0, 1, 2, 3 };
    const WipeTowerFootprint a = estimate_wipe_tower_footprint(machine_config(H2S, 4, false), WipeTowerType::Type1, filaments, 0.2, 20.);
    const WipeTowerFootprint b = estimate_wipe_tower_footprint(machine_config(H2S, 4, true), WipeTowerType::Type1, filaments, 0.2, 20.);
    INFO("off " << a.width << " x " << a.depth << ", on " << b.width << " x " << b.depth);
    CHECK(b.width * b.depth > a.width * a.depth * 1.5);
}

// ---- PR 3, owner test 2026-12-02: the H2S firmware also purges from the flush volumes in the file's settings after a
// load, even with M620.10 ... L0. With the tower taking the flush, the sliced file writes them as zeros; slicing (the
// tower, the moves) still uses the real values.
namespace {

std::string header_value(const std::string &gcode, const std::string &key)
{
    const std::string prefix = "; " + key + " = ";
    const size_t      pos    = gcode.find("\n" + prefix);
    if (pos == std::string::npos)
        return {};
    const size_t start = pos + 1 + prefix.size();
    return gcode.substr(start, gcode.find('\n', start) - start);
}

std::string zeros(size_t n)
{
    std::string out;
    for (size_t i = 0; i < n; ++i)
        out += i == 0 ? "0" : ",0";
    return out;
}

size_t value_count(const std::string &list) { return list.empty() ? 0 : size_t(std::count(list.begin(), list.end(), ',')) + 1; }

} // namespace

TEST_CASE("Tower-only flush: the H2S G-code writes the flush volumes as zeros, the tower keeps them", "[TowerOnlyFlush][GCode]")
{
    const size_t      filaments = 2;
    Print             off_print, on_print;
    Model             off_model, on_model;
    const std::string off = slice(off_print, off_model, machine_config(H2S, filaments, false), filaments);
    const std::string on  = slice(on_print, on_model, machine_config(H2S, filaments, true), filaments);

    CHECK_FALSE(off_print.exports_zeroed_flush_volumes());
    CHECK(on_print.exports_zeroed_flush_volumes());

    // Off: the real values. On: as many zeros.
    const std::string off_matrix = header_value(off, "flush_volumes_matrix");
    const std::string off_vector = header_value(off, "flush_volumes_vector");
    REQUIRE(value_count(off_matrix) == filaments * filaments);
    REQUIRE_FALSE(off_vector.empty());
    CHECK(off_matrix != zeros(filaments * filaments));
    CHECK(header_value(on, "flush_volumes_matrix") == zeros(value_count(off_matrix)));
    CHECK(header_value(on, "flush_volumes_vector") == zeros(value_count(off_vector)));

    // The slicing used the real matrix: the tower took prime + the real flush, the chute nothing.
    CHECK(on_print.full_print_config().opt_serialize("flush_volumes_matrix") == off_matrix);
    const ChangeCheck before = check_changes(off_print, false);
    const ChangeCheck after  = check_changes(on_print, true);
    REQUIRE(before.changes > 0);
    CHECK(after.chute_flushes == 0);
    CHECK(after.tower_volume > before.tower_volume + 0.9 * before.chute_volume);

    // The helper zeroes those two keys only, keeping their counts.
    DynamicPrintConfig cfg = machine_config(H2S, filaments, true);
    const std::string  layer_height = cfg.opt_serialize("layer_height");
    CHECK(zero_tower_flush_keys(cfg));
    CHECK(cfg.opt_serialize("flush_volumes_matrix") == zeros(filaments * filaments));
    CHECK(cfg.opt_serialize("layer_height") == layer_height);
    CHECK_FALSE(zero_tower_flush_keys(cfg));
}

TEST_CASE("Tower-only flush: the X1C G-code keeps the flush volumes", "[TowerOnlyFlush][GCode]")
{
    // The X1 / P1 family flushes with slicer G-code; its firmware reads no matrix, so nothing is zeroed there.
    Print             print;
    Model             model;
    const std::string gcode = slice(print, model, machine_config(X1C, 2, true), 2);
    CHECK_FALSE(print.exports_zeroed_flush_volumes());
    CHECK(header_value(gcode, "flush_volumes_matrix") == print.full_print_config().opt_serialize("flush_volumes_matrix"));
}

TEST_CASE("Tower-only flush: a sliced file's real flush volumes come back on opening", "[TowerOnlyFlush]")
{
    DynamicPrintConfig real;
    real.set_deserialize_strict({ { "flush_volumes_matrix", "0,364.5,208,0" }, { "flush_volumes_vector", "140,140,140,140" } });
    const std::string written = "{\n    \"flush_volumes_matrix\": [\n        \"0\",\n        \"0\"\n    ],\n    \"name\": \"project_settings\"\n}\n";

    std::string with_real = add_tower_flush_real_values(written, real);
    CHECK(with_real.find(tower_flush_real_value_key("flush_volumes_matrix")) != std::string::npos);
    // Everything save_to_json() wrote is still there, unchanged.
    CHECK(with_real.find(written.substr(1)) != std::string::npos);

    DynamicPrintConfig back;
    REQUIRE(take_tower_flush_real_values(with_real, back));
    CHECK(back.opt_serialize("flush_volumes_matrix") == real.opt_serialize("flush_volumes_matrix"));
    CHECK(back.opt_serialize("flush_volumes_vector") == real.opt_serialize("flush_volumes_vector"));
    CHECK(with_real.find(tower_flush_real_value_key("")) == std::string::npos);
    CHECK(with_real.find("\"name\": \"project_settings\"") != std::string::npos);

    // A file without them (every other file) is left alone.
    std::string plain = written;
    DynamicPrintConfig none;
    CHECK_FALSE(take_tower_flush_real_values(plain, none));
    CHECK(plain == written);
    CHECK(none.empty());
}

// ---- PR 2: the A1 and A1 mini (experimental). Their flush is slicer G-code like the X1's: four blocks behind
// {if flush_length_N > 1}, with wiper passes between them. The template also hands the firmware M620.10 A1 ... L[flush_length]
// (mm of filament) and, as on the H2S, the sliced file carries the flush volumes as zeros.
namespace {

DynamicPrintConfig a1_config(const Machine &m, size_t filaments, bool flush_into_tower)
{
    DynamicPrintConfig cfg = machine_config(m, filaments, flush_into_tower);
    // The A1 mini's bed is 180 mm: keep the 60 mm tower on it.
    cfg.set_deserialize_strict({ { "wipe_tower_x", 100. }, { "wipe_tower_y", 20. } });
    return cfg;
}

// The L of every "M620.10 A1 ..." line the plate tower's changes rendered (the last changes.size() of them; the first
// filament's load may run the template once more before them).
std::vector<double> a1_change_lengths(const Print &print, const std::string &gcode)
{
    const std::vector<std::pair<size_t, float>> changes = tower_changes(print);
    const std::vector<double>                   a1      = m620_10_lengths(gcode, '1');
    REQUIRE(!changes.empty());
    REQUIRE(a1.size() >= changes.size());
    std::vector<double> out(a1.end() - changes.size(), a1.end());
    for (size_t i = 0; i < changes.size(); ++i) {
        INFO("change " << i << " to filament " << changes[i].first << " chute purge " << changes[i].second << " mm3");
        CHECK_THAT(out[i], WithinAbs(expected_flush_length(print.config(), changes[i].first, changes[i].second), 0.01));
    }
    return out;
}

std::string uniform_matrix(size_t n, double volume)
{
    std::ostringstream ss;
    for (size_t from = 0; from < n; ++from)
        for (size_t to = 0; to < n; ++to)
            ss << (from == 0 && to == 0 ? "" : ",") << (from == to ? 0. : volume);
    return ss.str();
}

std::vector<std::string> tower_flush_warnings(const Print &print)
{
    std::vector<std::string> out;
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psWipeTower).warnings)
        if (w.message_id == int(PrintStateBase::SlicingTowerFlushLarge))
            out.push_back(w.message);
    return out;
}

double tower_area(const Print &print)
{
    const WipeTowerData &d = print.wipe_tower_data();
    return (double(d.width) + 2. * d.brim_width) * (double(d.depth) + 2. * d.brim_width);
}

} // namespace

TEST_CASE("Tower-only flush: A1 / A1 mini drop the chute flush blocks and send L0", "[TowerOnlyFlush][GCode]")
{
    const Machine *m         = GENERATE(&A1, &A1M);
    const size_t   filaments = GENERATE(size_t(2), size_t(4));
    DYNAMIC_SECTION(m->printer << ", " << filaments << " filaments")
    {
        Print             off_print, on_print;
        Model             off_model, on_model;
        const std::string off = slice(off_print, off_model, a1_config(*m, filaments, false), filaments);
        const std::string on  = slice(on_print, on_model, a1_config(*m, filaments, true), filaments);

        const ChangeCheck before = check_changes(off_print, false);
        const ChangeCheck after  = check_changes(on_print, true);
        REQUIRE(before.changes > 0);
        CHECK(after.changes == before.changes);
        CHECK(after.chute_flushes == 0);
        CHECK(after.tower_volume > before.tower_volume + 0.9 * before.chute_volume);
        CHECK(on_print.wipe_tower_data().depth > off_print.wipe_tower_data().depth + 1.f);

        // The four flush blocks ({if flush_length_N > 1}, each "; FLUSH_START") and the wiper passes between them
        // ("; WIPE") drop out; the high-temperature flush M109 goes with them.
        CHECK(lines_equal_to(off, "; FLUSH_START") > 0);
        CHECK(lines_equal_to(on, "; FLUSH_START") == 0);
        CHECK(lines_equal_to(on, "; WIPE") == 0);
        CHECK(lines_equal_to(on, "; always use highest temperature to flush") == 0);

        // M620.10 A1 ... L: the whole flush today, L0 with the tower taking it.
        for (const double l : a1_change_lengths(off_print, off))
            CHECK(l > 0.);
        for (const double l : a1_change_lengths(on_print, on))
            CHECK(l == 0.);

        // Everything else of the change macro stays: cut, load, long retraction, the spillage extrusion, the
        // calibration and the wiper passes after it.
        for (const char *step : { "M620 S", "M620.1 E", "M620.10 A0 ", "M620.11 ", "M621 S", "M9833 ", "M628 S0", "M629" }) {
            INFO(step);
            CHECK(count_of(on, step) == count_of(off, step));
        }
        const char *spill = m == &A1 ? "G1 E6 " : "G1 E5 ";
        CHECK(count_of(on, spill) == count_of(off, spill));
        CHECK(count_of(on, spill) >= after.changes);

        // The sliced file carries the flush volumes as zeros (as on the H2S); the tower used the real ones.
        CHECK_FALSE(off_print.exports_zeroed_flush_volumes());
        CHECK(on_print.exports_zeroed_flush_volumes());
        const std::string off_matrix = header_value(off, "flush_volumes_matrix");
        REQUIRE(value_count(off_matrix) == filaments * filaments);
        CHECK(header_value(on, "flush_volumes_matrix") == zeros(filaments * filaments));
        CHECK(header_value(on, "flush_volumes_vector") == zeros(value_count(header_value(off, "flush_volumes_vector"))));
        CHECK(on_print.full_print_config().opt_serialize("flush_volumes_matrix") == off_matrix);
    }
}

TEST_CASE("Tower-only flush: the setting off leaves the A1 / A1 mini G-code as it was", "[TowerOnlyFlush][GCode]")
{
    for (const Machine *m : { &A1, &A1M }) {
        INFO(m->printer);
        DynamicPrintConfig absent = a1_config(*m, 2, false);
        absent.erase("flush_into_prime_tower");
        Print             a_print, b_print;
        Model             a_model, b_model;
        const std::string a = slice(a_print, a_model, absent, 2);
        const std::string b = slice(b_print, b_model, a1_config(*m, 2, false), 2);
        CHECK(without_setting_lines(a) == without_setting_lines(b));
        CHECK(lines_equal_to(b, "; FLUSH_START") > 0);
        CHECK(tower_flush_warnings(b_print).empty());
    }
}

TEST_CASE("Tower-only flush: the large-tower threshold is 20 % of the bed", "[TowerOnlyFlush]")
{
    CHECK_THAT(tower_flush_large_share(), WithinAbs(0.2, 1e-12));
    const double a1_bed = 256. * 256.;
    CHECK_FALSE(tower_flush_tower_too_large(0.2 * a1_bed, a1_bed));
    CHECK(tower_flush_tower_too_large(0.2 * a1_bed + 1., a1_bed));
    CHECK_FALSE(tower_flush_tower_too_large(60. * 60., a1_bed));
    CHECK(tower_flush_tower_too_large(120. * 120., a1_bed));
    CHECK_FALSE(tower_flush_tower_too_large(1000., 0.));
}

TEST_CASE("Tower-only flush: a tower over 20 % of the bed raises one warning", "[TowerOnlyFlush][GCode]")
{
    const size_t filaments = 4;
    // The usual test flush: a small tower, no warning.
    {
        Print print;
        Model model;
        slice(print, model, a1_config(A1, filaments, true), filaments);
        REQUIRE(print.wipe_tower_data().flush_into_tower);
        CHECK_FALSE(tower_flush_tower_too_large(tower_area(print), 256. * 256.));
        CHECK(tower_flush_warnings(print).empty());
    }
    // A big flush on a wide tower: over 20 % of the 256 x 256 bed.
    DynamicPrintConfig big = a1_config(A1, filaments, true);
    big.set_deserialize_strict({ { "flush_volumes_matrix", uniform_matrix(filaments, 900.) },
                                 { "flush_multiplier", 1. },
                                 { "prime_tower_width", 100 },
                                 { "wipe_tower_x", 10. },
                                 { "wipe_tower_y", 5. } });
    {
        Print print;
        Model model;
        slice(print, model, big, filaments);
        INFO("tower " << print.wipe_tower_data().width << " x " << print.wipe_tower_data().depth);
        REQUIRE(tower_flush_tower_too_large(tower_area(print), 256. * 256.));
        const std::vector<std::string> w = tower_flush_warnings(print);
        REQUIRE(w.size() == 1);
        CHECK(w[0].find("Flush into prime tower") != std::string::npos);
        CHECK(w[0].find("% of the bed") != std::string::npos);
    }
    // The same flush with the setting off: the tower primes only, no warning.
    big.set_deserialize_strict({ { "flush_into_prime_tower", "0" } });
    {
        Print print;
        Model model;
        slice(print, model, big, filaments);
        CHECK_FALSE(print.wipe_tower_data().flush_into_tower);
        CHECK(tower_flush_warnings(print).empty());
    }
}
