#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

// Bambu firmware uses the " FEATURE: " style reserved tags, everything else the Slic3r-compatible
// "TYPE:" style, so which list applies depends on the printer kind passed in.
TEST_CASE("Reserved keyword detection follows the printer kind it is given", "[GCodeProcessor]")
{
    struct Case
    {
        const char *name;
        std::string gcode;
        bool        reserved_on_bbl;
        bool        reserved_on_non_bbl;
    };

    // Loop + DYNAMIC_SECTION rather than GENERATE(values<Case>): Catch2 v2 has no
    // StringMaker for the aggregate, and the project's test guide forbids reused SECTION names.
    const Case cases[] = {
        {"compatible feature tag", ";TYPE:Prime tower", false, true},
        {"compatible layer tag", ";LAYER_CHANGE", false, true},
        {"bbl feature tag", "; FEATURE: Outer wall", true, false},
        {"tag shared by both lists", ";_GP_FIRST_LINE_M73_PLACEHOLDER", true, true},
        {"bbl spells this one with a leading space", ";COLOR_CHANGE", false, true},
        {"ordinary comment", "; heat the bed", false, false},
        {"not a comment at all", "G1 X10 Y10 F3000", false, false},
        // A tag counts only as the whole comment's prefix, so neither a tag mentioned mid-comment
        // nor one trailing a real command is a reserved use.
        {"tag text later in the comment", "; the TYPE:Prime tower marker", false, false},
        {"tag trailing a command", "G1 X10 ;TYPE:Prime tower", false, false},
        // Orca #17993: the processor takes an indented tag as a tag, so it is a reserved use too.
        {"indented tag", "  ;TYPE:Prime tower", false, true},
        {"tab-indented bbl tag", "\t; FEATURE: Outer wall", true, false},
    };

    for (const auto &test_case : cases) {
        DYNAMIC_SECTION(test_case.name)
        {
            std::vector<std::string> tags;
            REQUIRE(GCodeProcessor::contains_reserved_tags(test_case.gcode, 5, tags, true) == test_case.reserved_on_bbl);

            tags.clear();
            REQUIRE(GCodeProcessor::contains_reserved_tags(test_case.gcode, 5, tags, false) == test_case.reserved_on_non_bbl);
        }
    }
}

TEST_CASE("Reserved keyword detection reports every offending line", "[GCodeProcessor]")
{
    const std::string gcode = ";TYPE:Prime tower\nG1 X10\n;LAYER_CHANGE\n";

    std::vector<std::string> tags;
    REQUIRE(GCodeProcessor::contains_reserved_tags(gcode, 5, tags, false));
    REQUIRE(tags.size() == 2);
    // Reported in the order they appear, which is what makes the max_count cut-off meaningful.
    CHECK(tags[0] == "TYPE:Prime tower");
    CHECK(tags[1] == "LAYER_CHANGE");

    SECTION("the reported count is capped at max_count")
    {
        tags.clear();
        REQUIRE(GCodeProcessor::contains_reserved_tags(gcode, 1, tags, false));
        CHECK(tags.size() == 1);
        CHECK(tags[0] == "TYPE:Prime tower");
    }

    SECTION("a max_count of zero still reports the first tag")
    {
        tags.clear();
        REQUIRE(GCodeProcessor::contains_reserved_tags(gcode, 0, tags, false));
        CHECK(tags.size() == 1);
    }

    SECTION("g-code with nothing reserved in it reports nothing")
    {
        tags.clear();
        CHECK_FALSE(GCodeProcessor::contains_reserved_tags("G28\n; home all axes\n", 5, tags, false));
        CHECK(tags.empty());
    }
}

TEST_CASE("GCodeProcessorResult move assignment transfers members the copy assignment used to miss", "[GCodeProcessor]")
{
    GCodeProcessorResult src;
    src.filename = "export.gcode";
    src.backtrace_enabled = true;
    src.support_traditional_timelapse = false;
    src.moves.emplace_back();
    GCodeProcessorResult dst;
    dst = std::move(src);
    REQUIRE(dst.filename == "export.gcode");
    REQUIRE(dst.backtrace_enabled);
    REQUIRE_FALSE(dst.support_traditional_timelapse);
    REQUIRE(dst.moves.size() == 1);
}

// Orca #16065: moves and lines_ends grow with the print, so reset() gives the memory back
// (capacity 0) instead of keeping it reserved until the next slice.
TEST_CASE("GCodeProcessorResult reset frees the moves and line ends memory", "[GCodeProcessor]")
{
    GCodeProcessorResult result;
    result.moves.resize(4096);
    result.lines_ends.assign(4096, 7);
    result.filename = "export.gcode";
    REQUIRE(result.moves.capacity() >= 4096);
    REQUIRE(result.lines_ends.capacity() >= 4096);

    result.reset();
    CHECK(result.moves.empty());
    CHECK(result.lines_ends.empty());
    CHECK(result.moves.capacity() == 0);
    CHECK(result.lines_ends.capacity() == 0);
}

TEST_CASE("GCodeProcessorResult move assignment after reset keeps the filament sequences", "[GCodeProcessor]")
{
    GCodeProcessorResult src;
    src.filament_change_sequence = { 0, 1, 0 };
    src.nozzle_change_sequence   = { 1, 0 };
    src.extruder_colors          = { "#FF8000", "#0080FF" };
    src.moves.resize(8);
    src.lines_ends.assign(8, 3);

    GCodeProcessorResult dst;
    dst.moves.resize(4096);
    dst.reset();
    dst = std::move(src);
    CHECK(dst.filament_change_sequence == std::vector<unsigned int>({ 0, 1, 0 }));
    CHECK(dst.nozzle_change_sequence == std::vector<unsigned int>({ 1, 0 }));
    CHECK(dst.extruder_colors == std::vector<std::string>({ "#FF8000", "#0080FF" }));
    CHECK(dst.moves.size() == 8);
    CHECK(dst.lines_ends.size() == 8);
}

TEST_CASE("GCodeProcessorResult copy assignment keeps the source and carries the full member set", "[GCodeProcessor]")
{
    GCodeProcessorResult src;
    src.filename = "export.gcode";
    src.backtrace_enabled = true;
    src.nozzle_hrc = 55;
    src.required_nozzle_HRC = {0, 3};
    src.filament_vitrification_temperature = {45, 60};
    src.support_traditional_timelapse = false;
    src.moves.emplace_back();
    GCodeProcessorResult dst;
    dst = src;
    REQUIRE(dst.filename == "export.gcode");
    REQUIRE(dst.backtrace_enabled);
    REQUIRE(dst.nozzle_hrc == 55);
    REQUIRE(dst.required_nozzle_HRC == std::vector<int>({0, 3}));
    REQUIRE(dst.filament_vitrification_temperature == std::vector<int>({45, 60}));
    REQUIRE_FALSE(dst.support_traditional_timelapse);
    REQUIRE(dst.moves.size() == 1);
    // The copy leaves the source intact.
    REQUIRE(src.moves.size() == 1);
    REQUIRE(src.filename == "export.gcode");
}

TEST_CASE("post-process lines_ends match newline offsets", "[GCodeProcessor]")
{
    auto make_config = [](bool by_time) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
        config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
        config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
        config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
        config.option<ConfigOptionFloat>("preheat_time")->value = by_time ? 30. : 0.;
        // Orca #11791: the processor's backtracked preheat also needs ooze prevention.
        config.option<ConfigOptionBool>("ooze_prevention")->value = true;
        config.option<ConfigOptionBool>("gcode_comments")->value = true;
        config.set_deserialize_strict({{"brim_type", "no_brim"},
                                       {"skirt_loops", "0"},
                                       {"layer_height", "0.2"},
                                       {"initial_layer_print_height", "0.2"},
                                       {"gcode_flavor", "marlin"}});
        return config;
    };

    auto run_case = [](DynamicPrintConfig config, bool by_time) {
        Print print;
        Model model;
        init_print({make_cube(40., 40., 20.), make_cube(40., 40., 20.)}, print, model, config, false);
        REQUIRE(model.objects.size() == 2);
        model.objects[0]->config.set("extruder", 1);
        model.objects[1]->config.set("extruder", 2);
        print.apply(model, config);
        print.is_BBL_printer() = false;

        GCodeProcessorResult result;
        const std::string    exported = Test::gcode(print, result);
        REQUIRE((exported.find("preheat T") != std::string::npos) == by_time);
        REQUIRE(exported.size() > GCodeProcessor::Output_Block_Size);

        std::vector<size_t> newline_ends;
        for (size_t i = exported.find('\n'); i != std::string::npos; i = exported.find('\n', i + 1))
            newline_ends.push_back(i + 1);
        REQUIRE(result.lines_ends.size() == newline_ends.size());
        const auto difference = std::mismatch(result.lines_ends.begin(), result.lines_ends.end(), newline_ends.begin());
        INFO("first difference at line " << (difference.first - result.lines_ends.begin() + 1));
        CHECK(difference.first == result.lines_ends.end());
    };

    SECTION("BySize") { run_case(make_config(false), false); }
    SECTION("ByTime") { run_case(make_config(true), true); }
}

TEST_CASE("Reloaded moves name their lines in G-code a script rewrote in place", "[GCodeProcessor]")
{
    Print print;
    Model model;
    Test::init_print({TestMesh::cube_20x20x20}, print, model);
    GCodeProcessorResult result;
    const std::string    gcode          = Test::gcode(print, result);
    const auto           exported_moves = result.moves;
    const auto           exported_lines_ends = result.lines_ends;

    // A script that prepends one comment and, writing in text mode on Windows, turns every LF into CRLF.
    const std::string prepended = ";EDITED\r\n";
    std::string       edited    = prepended;
    for (const char c : gcode) {
        if (c == '\n')
            edited += '\r';
        edited += c;
    }
    const boost::filesystem::path temp = Test::scratch_path();
    save_string_file(temp, edited);
    result.filename = temp.string();
    print.reload_gcode_moves(&result);

    std::vector<size_t> newline_ends;
    for (size_t i = edited.find('\n'); i != std::string::npos; i = edited.find('\n', i + 1))
        newline_ends.push_back(i + 1);
    CHECK(result.lines_ends == newline_ends);

    // A fresh re-parse of the file is not move-for-move identical to the export: it starts with its own
    // initial Noop move (gcode_id 0), and it splits some start-up moves such as the start G-code's
    // "G1 Z5 F5000 ; lift nozzle" into several travel segments. So the contract checked here is what the
    // Preview relies on: every exported move is still present, at the same position, and the line it names
    // in the rewritten file (one further down than before) holds the same G-code as the line it named at export.
    REQUIRE(result.moves.size() >= exported_moves.size());

    const auto line_text = [](const std::string &text, const std::vector<size_t> &ends, unsigned int id) {
        REQUIRE(id >= 1);
        REQUIRE(id <= ends.size());
        const size_t begin = id == 1 ? 0 : ends[id - 2];
        std::string  line  = text.substr(begin, ends[id - 1] - begin);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        return line;
    };

    std::unordered_multimap<unsigned int, const GCodeProcessorResult::MoveVertex *> reloaded_by_line;
    for (const auto &reloaded : result.moves)
        reloaded_by_line.emplace(reloaded.gcode_id, &reloaded);

    size_t                                      checked = 0;
    std::vector<std::pair<size_t, std::string>> failures;
    for (size_t i = 0; i < exported_moves.size(); ++i) {
        const auto &exported = exported_moves[i];
        if (exported.gcode_id == 0) // Moves not tied to a line (the initial Noop).
            continue;
        ++checked;
        const std::string wanted = line_text(gcode, exported_lines_ends, exported.gcode_id);
        bool              found  = false;
        const auto candidates = reloaded_by_line.equal_range(exported.gcode_id + 1);
        for (auto it = candidates.first; it != candidates.second && !found; ++it)
            found = (it->second->position - exported.position).norm() <= 1e-3f &&
                    line_text(edited, result.lines_ends, it->second->gcode_id) == wanted;
        if (!found && failures.size() < 5)
            failures.emplace_back(i, wanted);
    }
    for (const auto &failure : failures)
        INFO("exported move " << failure.first << " (" << failure.second << ") has no matching reloaded move");
    CHECK(checked > 100);
    CHECK(failures.empty());
    // Only the re-parse's extra start-up segments may be added, not a second copy of the print.
    CHECK(result.moves.size() < exported_moves.size() + 20);
}

TEST_CASE("Rewritten G-code that cannot be re-read keeps the moves and hides the G-code window", "[GCodeProcessor]")
{
    Print print;
    Model model;
    Test::init_print({TestMesh::cube_20x20x20}, print, model);
    GCodeProcessorResult result;
    const std::string    gcode          = Test::gcode(print, result);
    const auto           exported_moves = result.moves;

    // A script that strips the trailing config block, which the G-code reader needs.
    const size_t config_block = gcode.find("; CONFIG_BLOCK_START");
    REQUIRE(config_block != std::string::npos);
    const boost::filesystem::path temp = Test::scratch_path();
    save_string_file(temp, gcode.substr(0, config_block));
    result.filename = temp.string();
    print.reload_gcode_moves(&result);

    CHECK(result.lines_ends.empty());
    REQUIRE(result.moves.size() == exported_moves.size());
    CHECK(result.moves.back().gcode_id == exported_moves.back().gcode_id);
}

namespace {
// The trailing config block of an exported G-code, from a full config with two filaments plus the
// given values. ConfigBase::load_from_gcode_file() refuses a block of fewer than 80 values.
std::string two_filament_config_block(std::initializer_list<ConfigBase::SetDeserializeItem> items)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#00FF00"};
    config.set_deserialize_strict(items);
    std::string block = "; CONFIG_BLOCK_START\n";
    for (const std::string &key : config.keys())
        block += "; " + key + " = " + config.opt_serialize(key) + "\n";
    block += "; CONFIG_BLOCK_END\n";
    return block;
}
} // namespace

// Orca #15379: a G-code opened in the viewer gets its config from the file (the DynamicPrintConfig
// overload of apply_config), which never read manual_filament_change, so the MANUAL_TOOL_CHANGE
// comments of a manual-filament-change print did not switch the preview colour.
TEST_CASE("Loaded manual tool change comments switch subsequent moves when enabled", "[GCodeProcessor][Regression]")
{
    for (const bool manual_filament_change : { false, true }) {
        DYNAMIC_SECTION("manual_filament_change = " << manual_filament_change)
        {
            const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
            const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
            GCodeProcessor::s_IsBBLPrinter = false;

            const boost::filesystem::path temp = Test::scratch_path();
            const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
            std::string gcode = "; generated by OrcaSlicer\n"
                                "G90\nM83\nT0\n"
                                "G1 X10 Y10 Z0.2 F3000\n"
                                "G1 X20 E1\n"
                                "; MANUAL_TOOL_CHANGE T1\n"
                                "G1 X30\nG1 X40 E1\nG1 X50\nG1 X60 E1\n";
            // The block process_file() loads, as the standalone viewer does.
            gcode += two_filament_config_block({{"gcode_flavor", "marlin"},
                                                {"filament_type", "PLA;PETG"},
                                                {"manual_filament_change", manual_filament_change}});
            save_string_file(temp, gcode);

            GCodeProcessor processor;
            processor.process_file(temp.string());
            const GCodeProcessorResult &result = processor.get_result();
            REQUIRE(result.extruders_count == 2);

            constexpr unsigned int tool_change_line = 7;
            size_t before = 0;
            size_t after  = 0;
            for (const GCodeProcessorResult::MoveVertex &move : result.moves) {
                if (move.type != EMoveType::Extrude && move.type != EMoveType::Travel)
                    continue;
                CAPTURE(move.gcode_id);
                if (move.gcode_id < tool_change_line) {
                    ++before;
                    CHECK(move.extruder_id == 0);
                } else if (move.gcode_id > tool_change_line) {
                    ++after;
                    CHECK(move.extruder_id == (manual_filament_change ? 1 : 0));
                }
            }
            REQUIRE(before > 0);
            REQUIRE(after > 0);
        }
    }
}

// Orca #13741: the export pass picked the preheat temperature from m_layer_id, which by then holds
// the analysis pass's total layer count, so a tool change on the first layer was preheated to the
// other-layers temperature. It now follows the layer the export pass is in.
TEST_CASE("Preheat before a first-layer tool change uses the first-layer temperature", "[GCodeProcessor][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionInts>("nozzle_temperature")->values               = {200, 200};
    config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values = {230, 230};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionFloat>("preheat_time")->value                  = 30.;
    config.option<ConfigOptionBool>("ooze_prevention")->value                = true;
    config.set_deserialize_strict({{"brim_type", "no_brim"},
                                   {"skirt_loops", "0"},
                                   {"layer_height", "0.2"},
                                   {"initial_layer_print_height", "0.2"},
                                   {"gcode_flavor", "marlin"}});

    Print print;
    Model model;
    init_print({make_cube(20., 20., 2.), make_cube(20., 20., 2.)}, print, model, config, false);
    REQUIRE(model.objects.size() == 2);
    model.objects[0]->config.set("extruder", 1);
    model.objects[1]->config.set("extruder", 2);
    print.apply(model, config);
    print.is_BBL_printer() = false;
    const std::string gcode = Test::gcode(print);

    // "M104 S<temp> T1 ; preheat T1 time: ...", in G-code order.
    std::vector<std::string> preheats;
    for (size_t pos = gcode.find("; preheat T1"); pos != std::string::npos; pos = gcode.find("; preheat T1", pos + 1)) {
        const size_t line_start = gcode.rfind('\n', pos) + 1;
        preheats.emplace_back(gcode.substr(line_start, pos - line_start));
    }
    REQUIRE(preheats.size() >= 2);
    CAPTURE(preheats);
    // The first change to T1 is on the first layer; the last one is on a later layer.
    CHECK(preheats.front().find("M104 S230 T1") == 0);
    CHECK(preheats.back().find("M104 S200 T1") == 0);
}

// Orca #14663: the Elegoo Centauri Carbon 2 changes filament with M6211 T<n> L<purge length> ...;
// the time estimate now books the firmware's own change-and-purge time on it, and the purged
// filament shows in the flush statistics. Other printers ignore the command.
TEST_CASE("Elegoo M6211 filament changes are timed and their purge is counted", "[GCodeProcessor][Elegoo]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = false;

    // GCodeProcessorResult has a move assignment but no copy or move constructor.
    auto run = [](const std::string &printer_model, GCodeProcessorResult &out) {
        const boost::filesystem::path temp = Test::scratch_path();
        const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
        std::string gcode = "; generated by OrcaSlicer\n"
                            "G90\nM83\nM204 S1500\n"
                            // Start G-code: load the first filament (Centauri Carbon 2 profile form).
                            "M6211 A1 L200 T0 Q220 R220 S220\nT0\n"
                            "G1 X10 Y10 Z0.2 F3000\nG1 X60 E2 F1800\nG1 X60 Y60 E2\n"
                            // change_filament_gcode: swap to filament 2 and purge 100 mm of it.
                            "M6211 T1 L100 M300 N300 Q220 R240 S220\nT1\n"
                            "G1 X10 Y60 E2 F1800\nG1 X10 Y10 E2\n";
        gcode += two_filament_config_block({{"gcode_flavor", "klipper"},
                                            {"printer_model", printer_model},
                                            {"nozzle_volume", 10},
                                            {"machine_load_filament_time", 0},
                                            {"machine_unload_filament_time", 0},
                                            {"machine_tool_change_time", 0}});
        save_string_file(temp, gcode);
        GCodeProcessor processor;
        processor.process_file(temp.string());
        out = processor.extract_result();
    };

    GCodeProcessorResult elegoo;
    GCodeProcessorResult other;
    run("Elegoo Centauri Carbon 2", elegoo);
    run("Generic Klipper Printer", other);
    constexpr size_t           normal = static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal);

    // One change from filament 1 to 2 either way; the start G-code's load is not a change.
    CHECK(elegoo.print_statistics.total_filamentchanges == 1);
    CHECK(other.print_statistics.total_filamentchanges == 1);

    // Centauri Carbon 2 model: L200 at the start = 31 + 15 mm at F300 (3 s) + 2 intermediate purges
    // (22.7 s each) + the final one (25.883 s) = 105.283 s. L100 with R240 > S220 = 31 + 3 + 22.7 +
    // 25.883 + 20 / 1.36 (14.706 s) = 97.289 s.
    const float added = elegoo.print_statistics.modes[normal].time - other.print_statistics.modes[normal].time;
    CHECK_THAT(added, Catch::Matchers::WithinAbs(105.283 + 97.289, 0.5));

    // Purge: L200 of filament 1 at the start (the nozzle was empty), then L100 of filament 2, whose
    // first 10 mm^3 push out what was left of filament 1.
    const double area = PI * 0.875 * 0.875;
    REQUIRE(elegoo.print_statistics.flush_per_filament.count(0) == 1);
    REQUIRE(elegoo.print_statistics.flush_per_filament.count(1) == 1);
    CHECK_THAT(elegoo.print_statistics.flush_per_filament.at(0), Catch::Matchers::WithinAbs(200. * area + 10., 0.01));
    CHECK_THAT(elegoo.print_statistics.flush_per_filament.at(1), Catch::Matchers::WithinAbs(100. * area - 10., 0.01));
    CHECK(other.print_statistics.flush_per_filament.empty());
}

// The H2D / H2C (and X2D, H2S, P2S, A2L, H3C) change_filament_gcode lets the firmware flush (M620.10 ... L<flush_length>)
// and describes that flush to the slicer between "; VFLUSH_START" and "; VFLUSH_END": virtual moves ";VG1 E<mm> F<mm/min>"
// and waits "SYNC T<s>". The processor read none of it, so the flush of these printers was in neither the flushed
// filament (header, result.json, legend) nor the time. The X1 Carbon / A1 form ("; FLUSH_START", real G1 E moves) is
// unchanged, and both book the same volume.
TEST_CASE("A Bambu firmware flush (VFLUSH) counts as flushed filament and as time", "[GCodeProcessor][Flush]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = true;

    // Filament 1 prints, the change to filament 2 runs `change`, filament 2 prints.
    auto run = [](const std::string &change, GCodeProcessorResult &out) {
        const boost::filesystem::path temp = Test::scratch_path();
        const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
        std::string gcode = "; generated by OrcaSlicer\n"
                            "G90\nM83\nT0\n"
                            "G1 X10 Y10 Z0.2 F3000\nG1 X60 E2 F1800\nG1 X60 Y60 E2\n"
                            "T1\n" + change +
                            "G1 X10 Y60 E2 F1800\nG1 X10 Y10 E2\n";
        gcode += two_filament_config_block({{"gcode_flavor", "marlin"},
                                            {"nozzle_volume", 10},
                                            {"machine_load_filament_time", 0},
                                            {"machine_unload_filament_time", 0},
                                            {"machine_tool_change_time", 0}});
        save_string_file(temp, gcode);
        GCodeProcessor processor;
        processor.process_file(temp.string());
        out = processor.extract_result();
    };
    constexpr size_t normal = static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal);
    const double     area   = PI * 0.875 * 0.875;

    GCodeProcessorResult none;
    run("", none);
    CHECK(none.print_statistics.flush_per_filament.empty());

    SECTION("the virtual moves are 100 mm of flush and their time, the SYNC waits are time")
    {
        GCodeProcessorResult flushed;
        // The H2D template's shape for flush_length 100: 41.5 mm at the slower filament's rate, the rest at the new one's.
        run("; VFLUSH_START\n\n;VG1 E41.5 F600\n;VG1 E58.5 F300\n\nSYNC T10\n\n; compensate for heating and cooling\n"
            "SYNC T2.5\nSYNC T-1\n\n; VFLUSH_END\n",
            flushed);
        const PrintEstimatedStatistics &ps = flushed.print_statistics;
        CAPTURE(ps.flush_per_filament, ps.total_volumes_per_extruder);
        // The first nozzle_volume (10 mm^3) pushes out filament 1, the rest is filament 2.
        REQUIRE(ps.flush_per_filament.count(0) == 1);
        REQUIRE(ps.flush_per_filament.count(1) == 1);
        CHECK_THAT(ps.flush_per_filament.at(0), Catch::Matchers::WithinAbs(10., 0.01));
        CHECK_THAT(ps.flush_per_filament.at(1), Catch::Matchers::WithinAbs(100. * area - 10., 0.01));
        // Used filament includes the flush.
        CHECK_THAT(ps.total_volumes_per_extruder.at(1) - none.print_statistics.total_volumes_per_extruder.at(1),
                   Catch::Matchers::WithinAbs(100. * area - 10., 0.01));
        // 41.5 mm at 600 mm/min (4.15 s) + 58.5 mm at 300 mm/min (11.7 s) + 10 s + 2.5 s; a negative wait adds nothing.
        const float added = ps.modes[normal].time - none.print_statistics.modes[normal].time;
        CHECK_THAT(added, Catch::Matchers::WithinAbs(4.15 + 11.7 + 10. + 2.5, 0.01));
        // Still one filament change.
        CHECK(ps.total_filamentchanges == none.print_statistics.total_filamentchanges);
    }

    SECTION("outside a VFLUSH block a virtual move is time only, a SYNC line nothing")
    {
        GCodeProcessorResult outside;
        // The template's deretract after T (";VG1 E4 ...", timed as Bambu Studio times it) and the start G-code's
        // "SYNC R0 T120 ; Adjust estimated time" (not read).
        run(";VG1 E4 F600\n;VG1 E4 F300\nSYNC R0 T120\n", outside);
        CHECK(outside.print_statistics.flush_per_filament.empty());
        const float added = outside.print_statistics.modes[normal].time - none.print_statistics.modes[normal].time;
        CHECK_THAT(added, Catch::Matchers::WithinAbs(0.4 + 0.8, 0.01));
    }
    SECTION("switched off (GCodeProcessor::s_EstimateVirtualFlush, for tests), nothing is read")
    {
        const bool was = GCodeProcessor::s_EstimateVirtualFlush;
        const ScopeGuard restore([was] { GCodeProcessor::s_EstimateVirtualFlush = was; });
        GCodeProcessor::s_EstimateVirtualFlush = false;
        GCodeProcessorResult off;
        run("; VFLUSH_START\n;VG1 E41.5 F600\nSYNC T10\n; VFLUSH_END\n;VG1 E4 F600\n", off);
        CHECK(off.print_statistics.flush_per_filament.empty());
        CHECK_THAT(off.print_statistics.modes[normal].time, Catch::Matchers::WithinAbs(none.print_statistics.modes[normal].time, 1e-4));
    }

    SECTION("a FLUSH_START block of real moves books the same flush as before")
    {
        GCodeProcessorResult real;
        run("; FLUSH_START\nG1 E41.5 F600\nG1 E58.5 F300\n; FLUSH_END\n", real);
        const PrintEstimatedStatistics &ps = real.print_statistics;
        REQUIRE(ps.flush_per_filament.count(0) == 1);
        REQUIRE(ps.flush_per_filament.count(1) == 1);
        CHECK_THAT(ps.flush_per_filament.at(0), Catch::Matchers::WithinAbs(10., 0.01));
        CHECK_THAT(ps.flush_per_filament.at(1), Catch::Matchers::WithinAbs(100. * area - 10., 0.01));
        // The planner times the real E moves (about 15.85 s with acceleration).
        const float added = ps.modes[normal].time - none.print_statistics.modes[normal].time;
        CHECK(added > 15.f);
        CHECK(added < 17.f);
    }
}

// 2.4.9.3: a single-colour X1 Carbon print on filament 3 of 4 was listed by Bambu Connect as using filaments
// 1 and 3. The processor starts on the placeholder filament 0, so the first T2 was booked as a change from
// filament 0: since #1002 read nozzle_volume in a slice, the nozzle_volume share of the start sequence's
// "G1 E2 ; Compensate for filament spillage" flush went to filament 1, which slice_info.config and the plate
// json then listed; and the legend counted 1 filament change. The first selection is a load (BambuStudio /
// OrcaSlicer start with no filament).
namespace {
std::string four_filament_config_block(const std::string &flavor = "marlin")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(1);
    config.set_num_filaments(4);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75, 1.75, 1.75};
    config.option<ConfigOptionFloats>("filament_density")->values  = {1.24, 1.24, 1.24, 1.24};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#000000", "#FFFFFF", "#56B7E6", "#FF0000"};
    config.set_deserialize_strict({{"gcode_flavor", flavor},
                                   {"nozzle_volume", 107},
                                   {"machine_load_filament_time", 0},
                                   {"machine_unload_filament_time", 0},
                                   {"machine_tool_change_time", 0}});
    std::string block = "; CONFIG_BLOCK_START\n";
    for (const std::string &key : config.keys())
        block += "; " + key + " = " + config.opt_serialize(key) + "\n";
    block += "; CONFIG_BLOCK_END\n";
    return block;
}

// The X1 Carbon start sequence for filament <t> (T<t>): the start G-code's AMS load, then the first layer's
// change_filament_gcode with its flush, then a model extrusion; <then> is appended (a later change, say).
std::string x1c_like_gcode(int t, const std::string &then = {})
{
    const std::string T = "T" + std::to_string(t);
    std::string gcode = "; generated by OrcaSlicer\n"
                        "G90\nM83\nG1 X60 F12000\n"
                        "M620 M\nM620 S" + std::to_string(t) + "A ; switch material if AMS exist\n"
                        "    M109 S220\n    G1 X20 Y50 F12000\n    G1 Y-3\n    " + T + "\n    G1 X54 F12000\n    M400\n"
                        "M621 S" + std::to_string(t) + "A\nM620.1 E F399.119 T240\n"
                        "; custom gcode start\nM620 S" + std::to_string(t) + "A\nG1 X20 Y50 F21000\n"
                        "M620.1 E F399 T240\n" + T + "\nM620.1 E F399 T240\nG92 E0\n"
                        "; FLUSH_START\nM400\nM109 S220\n"
                        "G1 E2 F399 ;Compensate for filament spillage during waiting temperature\n"
                        "; FLUSH_END\nM400\nG92 E0\nG1 E-2 F1800\nG1 X165 F15000\nM621 S" + std::to_string(t) + "A\n"
                        "; custom gcode end\n"
                        "G1 X10 Y10 Z0.2 F3000\nG1 E2 F1800\nG1 X60 Y10 E5 F1800\nG1 X60 Y60 E5\n" + then;
    return gcode + four_filament_config_block();
}

void process_x1c_like(const std::string &gcode, GCodeProcessorResult &out)
{
    const boost::filesystem::path temp = Test::scratch_path();
    const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
    save_string_file(temp, gcode);
    GCodeProcessor processor;
    processor.process_file(temp.string());
    out = processor.extract_result();
}

std::vector<int> slice_info_filament_ids(GCodeProcessorResult &result)
{
    PlateData plate;
    plate.parse_filament_info(&result);
    std::vector<int> ids;
    for (const FilamentInfo &info : plate.slice_filaments_info)
        ids.push_back(info.id);
    return ids;
}
} // namespace

TEST_CASE("A print on one filament reports that filament only, whichever it is", "[GCodeProcessor][Regression]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = false;
    const double area = PI * 0.875 * 0.875;

    for (const int t : {2, 0}) {
        DYNAMIC_SECTION("filament " << t + 1 << " of 4")
        {
            GCodeProcessorResult result;
            process_x1c_like(x1c_like_gcode(t), result);
            const PrintEstimatedStatistics &ps = result.print_statistics;
            CAPTURE(ps.total_volumes_per_extruder, ps.flush_per_filament, ps.model_volumes_per_extruder);

            // Usage, flush and model volume: filament t only. The 2 mm start flush is filament t's own
            // (10 mm of model extrusion + the 2 mm flush; unretracts outside a flush are not usage).
            REQUIRE(ps.total_volumes_per_extruder.size() == 1);
            REQUIRE(ps.total_volumes_per_extruder.count(size_t(t)) == 1);
            CHECK_THAT(ps.total_volumes_per_extruder.at(size_t(t)), Catch::Matchers::WithinAbs(12. * area, 0.01));
            REQUIRE(ps.flush_per_filament.size() == 1);
            CHECK_THAT(ps.flush_per_filament.at(size_t(t)), Catch::Matchers::WithinAbs(2. * area, 0.01));
            REQUIRE(ps.model_volumes_per_extruder.size() == 1);
            CHECK(ps.model_volumes_per_extruder.count(size_t(t)) == 1);

            // Loading the first filament is not a filament change ("Filament change times" in the legend).
            CHECK(ps.total_filamentchanges == 0);

            // The slice_info.config list (and from it the plate json and Bambu Connect's mapping).
            CHECK(slice_info_filament_ids(result) == std::vector<int>{t});
        }
    }
}

// The Snapmaker U1 form of the same print (a user report: everything on tool 4 of PLA, PLA, PETG, PETG). The
// U1 start G-code selects T{initial_extruder}, runs its Klipper macros and draws a prime line; no FLUSH_START
// tags. Only tool 4 may be reported as used, and no filament change is counted.
TEST_CASE("A U1 print on tool 4 reports tool 4 only", "[GCodeProcessor][Regression]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = false;
    const double area = PI * 0.875 * 0.875;

    const std::string gcode = "; generated by OrcaSlicer\n"
                              "PRINT_START\nG28 X Y\nT3\nG90\nSM_PRINT_AUTO_FEED EXTRUDER=0\nSM_PRINT_AUTO_FEED EXTRUDER=3\n"
                              "M104 S0 T0 A0\nM104 S0 T1 A0\nM104 T3 S240\nT3\nM109 T3 S240\n"
                              "SM_PRINT_PREEXTRUDE_FILAMENT INDEX=3\nT3\nG28 Z\n"
                              "G90\nG1 Z1.5\nG0 X85 Y1 Z2 F18000\nG1 Z0.2\nM83\nG1 X185 E15 F360\nG1 Z1.5\n"
                              "T3\nG1 X10 Y10 Z0.2 F3000\nG1 X60 Y10 E5 F1800\nG1 X60 Y60 E5\n" +
                              four_filament_config_block("klipper");
    GCodeProcessorResult result;
    process_x1c_like(gcode, result);
    const PrintEstimatedStatistics &ps = result.print_statistics;
    CAPTURE(ps.total_volumes_per_extruder, ps.flush_per_filament);

    REQUIRE(ps.total_volumes_per_extruder.size() == 1);
    REQUIRE(ps.total_volumes_per_extruder.count(3) == 1);
    CHECK_THAT(ps.total_volumes_per_extruder.at(3), Catch::Matchers::WithinAbs(25. * area, 0.01));
    CHECK(ps.flush_per_filament.empty());
    CHECK(ps.total_filamentchanges == 0);
    CHECK(slice_info_filament_ids(result) == std::vector<int>{3});
}

TEST_CASE("After the first filament, a change still splits its flush with the nozzle volume", "[GCodeProcessor][Regression]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = false;
    const double area = PI * 0.875 * 0.875;

    // Filament 3, then a change to filament 1 that flushes 100 mm: its first 107 mm^3 are filament 3.
    GCodeProcessorResult result;
    process_x1c_like(x1c_like_gcode(2, "T0\n; FLUSH_START\nG1 E100 F300\n; FLUSH_END\nG1 X10 Y60 E5 F1800\n"), result);
    const PrintEstimatedStatistics &ps = result.print_statistics;
    CAPTURE(ps.total_volumes_per_extruder, ps.flush_per_filament);

    CHECK(ps.total_filamentchanges == 1);
    REQUIRE(ps.flush_per_filament.size() == 2);
    CHECK_THAT(ps.flush_per_filament.at(2), Catch::Matchers::WithinAbs(2. * area + 107., 0.01));
    CHECK_THAT(ps.flush_per_filament.at(0), Catch::Matchers::WithinAbs(100. * area - 107., 0.01));
    CHECK(slice_info_filament_ids(result) == std::vector<int>{0, 2});
}

// ---------------------------------------------------------------------------------------------
// Orca #16291: centers of mass. The processor sums each extrusion's mass into the plate, the object
// instance and the connected body it lies in, in memory only (nothing is written to the G-code).
// Adapted from upstream: our Test::init_print has no copies/overrides arguments, so models are built
// by hand where needed, and the separated-infills variant is left out (#16274 is not ported).

namespace {

void process_mass_gcode(const std::string &gcode, GCodeProcessorResult &result)
{
    FullPrintConfig config;
    config.gcode_flavor.value = gcfMarlinFirmware;
    // s_IsBBLPrinter selects the "; FEATURE: " role tags the G-code uses.
    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = true;
    const boost::filesystem::path temp = Test::scratch_path();
    const ScopeGuard              remove_temp([&temp] { boost::filesystem::remove(temp); });
    save_string_file(temp, gcode);
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.process_file(temp.string());
    result = processor.extract_result();
}

// Objects A and B on the first layer and A again on the second, with A's brim and support. The skirt and the
// prime tower belong to neither.
void process_two_objects(GCodeProcessorResult &result)
{
    std::ostringstream gcode;
    gcode << "M83\nG90\n"
          << "; CHANGE_LAYER\n; LAYER_HEIGHT: 0.2\nG1 Z0.2 F12000\n"
          << "; FEATURE: Skirt\nG1 X0 Y100 E5 F3000\n"
          << "; FEATURE: Brim\nG1 X8 Y8 F12000\nG1 X12 Y8 E1 F3000\n"
          << "; FEATURE: Support\nG1 X10 Y20 F12000\nG1 X10 Y30 E1 F3000\n"
          << "; FEATURE: Outer wall\nG1 X10 Y10 F12000\nG1 X20 Y10 E1 F3000\n"
          << "; FEATURE: Outer wall\nG1 X50 Y50 F12000\nG1 X60 Y50 E2 F3000\n"
          << "; FEATURE: Prime tower\nG1 X80 Y80 F12000\nG1 X90 Y80 E1 F3000\n"
          << "; CHANGE_LAYER\n; LAYER_HEIGHT: 0.2\nG1 Z0.4 F12000\n"
          << "; FEATURE: Outer wall\nG1 X10 Y10 F12000\nG1 X20 Y10 E1 F3000\n";
    process_mass_gcode(gcode.str(), result);
}

// Bead centers of process_two_objects(), half the 0.2 mm layer below the nozzle.
const Vec3d a_brim(10., 8., 0.1), a_support(10., 25., 0.1), a_wall_0(15., 10., 0.1), a_wall_1(15., 10., 0.3), b_wall(55., 50., 0.1);

Vec3d center_of(const GCodeProcessorResult::ObjectMass::Sum &sum) { return sum.moment / sum.mass; }

// One filament, so each bead weighs as much as the E it was extruded with.
Vec3d weighted_center(std::initializer_list<std::pair<double, Vec3d>> beads)
{
    double mass   = 0.;
    Vec3d  moment = Vec3d::Zero();
    for (const auto &[e, center] : beads) {
        mass += e;
        moment += e * center;
    }
    return moment / mass;
}

const GCodeProcessorResult::ObjectMass &nearest_mass(const std::vector<GCodeProcessorResult::ObjectMass> &masses, const Vec3d &center)
{
    return *std::min_element(masses.begin(), masses.end(), [&center](const auto &l, const auto &r) {
        return (center_of(l.total()) - center).squaredNorm() < (center_of(r.total()) - center).squaredNorm();
    });
}

ModelObject *add_cube_object(Model &model, const Vec3d &offset)
{
    ModelObject *object = model.add_object();
    object->name        = "cube.stl";
    object->add_volume(mesh(TestMesh::cube_20x20x20));
    object->add_instance()->set_offset(offset);
    object->ensure_on_bed();
    return object;
}

} // namespace

TEST_CASE("The plate's center of mass takes every extrusion of G-code without a print behind it", "[GCodeProcessor][CenterOfMass]")
{
    GCodeProcessorResult result;
    process_two_objects(result);

    CHECK(result.object_masses.empty());
    CHECK(result.body_masses.empty());
    const GCodeProcessorResult::ObjectMass &plate = result.plate_mass;
    REQUIRE(plate.printed_up_to_layer.size() == 2);
    CHECK_THAT((center_of(plate.printed_up_to_layer.front()) -
                weighted_center({ { 1., a_brim }, { 1., a_support }, { 1., a_wall_0 }, { 2., b_wall } })).norm(),
               Catch::Matchers::WithinAbs(0., 1e-5));
    CHECK_THAT((center_of(plate.printed_up_to_layer.back()) -
                weighted_center({ { 1., a_brim }, { 1., a_support }, { 1., a_wall_0 }, { 2., b_wall }, { 1., a_wall_1 } })).norm(),
               Catch::Matchers::WithinAbs(0., 1e-5));

    // Each bead weighs its volume at the default density and spreads along its move, (a^2 + ab + b^2) / 3 for one from
    // a to b: the brim from x 8 to 12 at y 8, the support at x 10 from y 20 to 30, A's walls from x 10 to 20 at y 10 and
    // B's from x 50 to 60 at y 50 with twice the filament, all at z 0.1 but A's second wall at 0.3.
    const GCodeProcessorResult::ObjectMass::Sum total = plate.total();
    CHECK_THAT(total.mass / total.volume, Catch::Matchers::WithinRel(double(DEFAULT_FILAMENT_DENSITY), 1e-6));
    const Vec3d second = total.second / total.mass;
    CHECK_THAT(second.x(), Catch::Matchers::WithinRel((304. / 3. + 100. + 2. * 700. / 3. + 2. * 9100. / 3.) / 6., 1e-6));
    CHECK_THAT(second.y(), Catch::Matchers::WithinRel((64. + 1900. / 3. + 2. * 100. + 2. * 2500.) / 6., 1e-6));
    CHECK_THAT(second.z(), Catch::Matchers::WithinRel((5. * 0.01 + 0.09) / 6., 1e-5));
    // The beads' center lines, brim and support included, from the first layer's bottom to the second's top.
    CHECK_THAT((plate.box.min - Vec3d(8., 8., 0.)).norm(), Catch::Matchers::WithinAbs(0., 1e-5));
    CHECK_THAT((plate.box.max - Vec3d(60., 50., 0.4)).norm(), Catch::Matchers::WithinAbs(0., 1e-5));
}

TEST_CASE("Each sliced cube's center of mass is its center, and the brim lowers the plate's printed one", "[GCodeProcessor][CenterOfMass]")
{
    const bool copies = GENERATE(false, true);
    INFO((copies ? "two copies of one cube" : "two cubes"));
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "skirt_loops", 0 }, { "brim_type", "outer_only" }, { "brim_width", 5 }, { "combine_brims", 0 } });
    Print print;
    Model model;
    ModelObject *first = add_cube_object(model, Vec3d(80., 80., 0.));
    if (copies) {
        first->add_instance()->set_offset(Vec3d(130., 80., 0.));
        first->ensure_on_bed();
    } else
        add_cube_object(model, Vec3d(130., 80., 0.));
    print.apply(model, config);
    print.validate();
    GCodeProcessorResult result;
    Test::gcode(print, result);

    CHECK(result.body_masses.empty());
    REQUIRE(result.object_masses.size() == 2);
    for (const ModelObject *object : model.objects)
        for (size_t instance = 0; instance < object->instances.size(); ++instance) {
            const BoundingBoxf3 box    = object->instance_bounding_box(instance);
            const Vec3d         center = box.center();
            // Off the center only by the infill's alignment and the top and bottom shells.
            const GCodeProcessorResult::ObjectMass &mass = nearest_mass(result.object_masses, center);
            const Vec3d                             part = center_of(mass.total());
            CHECK_THAT(part.x(), Catch::Matchers::WithinAbs(center.x(), 0.5));
            CHECK_THAT(part.y(), Catch::Matchers::WithinAbs(center.y(), 0.5));
            CHECK_THAT(part.z(), Catch::Matchers::WithinAbs(center.z(), 1.));
            // The outer walls' center lines run half a line inside the cube's sides.
            for (int axis = 0; axis < 3; ++axis) {
                CHECK_THAT(mass.box.min[axis], Catch::Matchers::WithinAbs(box.min[axis], 0.3));
                CHECK_THAT(mass.box.max[axis], Catch::Matchers::WithinAbs(box.max[axis], 0.3));
            }
        }
    GCodeProcessorResult::ObjectMass::Sum objects;
    for (const GCodeProcessorResult::ObjectMass &object : result.object_masses)
        objects.add(object.total());
    const GCodeProcessorResult::ObjectMass::Sum plate = result.plate_mass.total();
    CHECK(plate.mass > objects.mass);
    CHECK(center_of(plate).z() < center_of(objects).z());
}

TEST_CASE("Each cube's raft is its support, centered below it", "[GCodeProcessor][CenterOfMass]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "skirt_loops", 0 }, { "brim_type", "no_brim" }, { "raft_layers", 3 } });
    Print print;
    Model model;
    Test::init_print({ TestMesh::cube_20x20x20, TestMesh::cube_20x20x20 }, print, model, config);
    GCodeProcessorResult result;
    Test::gcode(print, result);

    REQUIRE(result.support_masses.size() == 2);
    REQUIRE(result.object_masses.size() == 2);
    for (size_t i = 0; i < 2; ++i) {
        const GCodeProcessorResult::ObjectMass::Sum support = result.support_masses[i].total();
        const Vec3d                                 object  = center_of(result.object_masses[i].total());
        REQUIRE(support.mass > 0.);
        CHECK_THAT(center_of(support).x(), Catch::Matchers::WithinAbs(object.x(), 1.));
        CHECK_THAT(center_of(support).y(), Catch::Matchers::WithinAbs(object.y(), 1.));
        CHECK(center_of(support).z() < 1.);
    }
}

TEST_CASE("A spiral vase cube counts all its extrusions, rising through each layer", "[GCodeProcessor][CenterOfMass]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "skirt_loops", 0 }, { "brim_type", "no_brim" }, { "spiral_mode", 1 }, { "wall_loops", 1 },
                                    { "top_shell_layers", 0 }, { "sparse_infill_density", 0 } });
    Print print;
    Model model;
    Test::init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    GCodeProcessorResult result;
    Test::gcode(print, result);

    REQUIRE(result.object_masses.size() == 1);
    CHECK_THAT(result.object_masses.front().total().mass, Catch::Matchers::WithinRel(result.plate_mass.total().mass, 1e-6));
}

TEST_CASE("Each separate part of an assembly gets its center of mass, overlapping parts one", "[GCodeProcessor][CenterOfMass]")
{
    const bool overlapping = GENERATE(false, true);
    INFO((overlapping ? "overlapping parts" : "separate parts"));
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "skirt_loops", 0 }, { "brim_type", "no_brim" } });
    TriangleMesh first  = mesh(TestMesh::cube_20x20x20);
    TriangleMesh second = mesh(TestMesh::cube_20x20x20);
    first.translate(50, 50, 0);
    second.translate(overlapping ? 60 : 90, 50, 0);
    Print        print;
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "assembly.stl";
    object->add_volume(std::move(first), ModelVolumeType::MODEL_PART, false);
    object->add_volume(std::move(second), ModelVolumeType::MODEL_PART, false);
    object->add_instance();
    object->ensure_on_bed();
    print.apply(model, config);
    print.validate();
    GCodeProcessorResult result;
    Test::gcode(print, result);

    REQUIRE(result.object_masses.size() == 1);
    CHECK(result.object_masses.front().assembly);
    // One body is the object itself.
    if (overlapping) {
        CHECK(result.body_masses.empty());
        return;
    }
    REQUIRE(result.body_masses.size() == 2);
    for (const ModelVolume *volume : object->volumes) {
        const Vec3d center = volume->mesh().transformed_bounding_box(object->instances.front()->get_matrix() * volume->get_matrix()).center();
        const Vec3d part   = center_of(nearest_mass(result.body_masses, center).total());
        CHECK_THAT(part.x(), Catch::Matchers::WithinAbs(center.x(), 0.5));
        CHECK_THAT(part.y(), Catch::Matchers::WithinAbs(center.y(), 0.5));
        CHECK_THAT(part.z(), Catch::Matchers::WithinAbs(center.z(), 1.));
    }
}

TEST_CASE("Each extrusion weighs its filament's density", "[GCodeProcessor][CenterOfMass]")
{
    // Two like cubes, the second's filament three times as dense.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
    config.option<ConfigOptionFloats>("filament_density")->values  = { 1., 3. };
    config.option<ConfigOptionBool>("enable_prime_tower")->value   = false;
    config.set_deserialize_strict({ { "skirt_loops", 0 }, { "brim_type", "no_brim" } });
    Print print;
    Model model;
    add_cube_object(model, Vec3d(80., 80., 0.));
    add_cube_object(model, Vec3d(130., 80., 0.))->volumes.front()->config.set("extruder", 2);
    print.apply(model, config);
    print.validate();
    GCodeProcessorResult result;
    Test::gcode(print, result);

    REQUIRE(result.object_masses.size() == 2);
    std::vector<const GCodeProcessorResult::ObjectMass *> masses;
    for (const ModelObject *object : model.objects)
        masses.emplace_back(&nearest_mass(result.object_masses, object->instance_bounding_box(0).center()));
    CHECK_THAT(masses[1]->total().mass / masses[0]->total().mass, Catch::Matchers::WithinRel(3., 0.02));
    // The plate's center lies three quarters of the way to the dense cube.
    const Vec3d plate = center_of(result.plate_mass.total());
    const Vec3d light = center_of(masses[0]->total());
    const Vec3d dense = center_of(masses[1]->total());
    CHECK_THAT((plate - light).dot(dense - light) / (dense - light).squaredNorm(), Catch::Matchers::WithinAbs(0.75, 0.01));
}

// Ported from OrcaSlicer #18097.
TEST_CASE("Prime tower volume is credited to the filament that extruded it", "[GCodeProcessor][Regression]")
{
    // T0 prints a sparse tower stretch of 2 mm of filament with no tool change block around it, then a
    // tool change block switches to T1, which purges 1 mm. Both filaments share one nozzle, or each
    // has its own. (Edge's nozzle_volume is one value and defaults to 0, so no flush split is in play.)
    const bool own_nozzles = GENERATE(false, true);
    FullPrintConfig config;
    config.gcode_flavor.value       = gcfMarlinFirmware;
    config.filament_diameter.values = { 1.75, 1.75 };
    config.filament_map.values      = own_nozzles ? std::vector<int>{ 1, 2 } : std::vector<int>{ 1, 1 };
    if (own_nozzles)
        config.nozzle_diameter.values = { 0.4, 0.4 };
    const std::string tower       = "; FEATURE: " + ExtrusionEntity::role_to_string(erWipeTower) + "\n";
    const std::string tower_start = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n";
    const std::string tower_end   = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n";
    const std::string gcode = "M83\nG90\nT0\n; CHANGE_LAYER\nG1 X10 Y10 Z0.2 F12000\n" + tower +
                              "G1 X20 Y10 E1\nG1 X20 Y20 E1\n" + tower_start + "T1\n" + tower + "G1 X30 Y20 E1\n" + tower_end;

    // s_IsBBLPrinter selects the "; FEATURE: " tags this G-code uses.
    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = true;
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("tower.gcode");
    processor.process_buffer(gcode);
    processor.finalize(false);

    INFO("own nozzles " << own_nozzles);
    const std::map<size_t, double> &volumes    = processor.result().print_statistics.wipe_tower_volumes_per_extruder;
    const double                    mm3_per_mm = PI / 4. * 1.75 * 1.75;
    REQUIRE(volumes.count(0) == 1);
    REQUIRE(volumes.count(1) == 1);
    CHECK_THAT(volumes.at(0), Catch::Matchers::WithinRel(2. * mm3_per_mm, 0.01));
    CHECK_THAT(volumes.at(1), Catch::Matchers::WithinRel(1. * mm3_per_mm, 0.01));
}

// Orca #17328: the comment carries the first layer's time, not the start G-code's time. A 50 mm move at
// F60 (1 mm/s) makes the start block about 50 s, so the two times format to different strings and the
// check below tells them apart. As upstream sums it, the first layer's time is everything up to the second
// layer change, the start G-code included.
TEST_CASE("The estimated first layer time comment reports the first layer", "[GCodeProcessor][Regression][Orca17328]")
{
    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, { { "machine_start_gcode", "G1 X50 Y50 Z0.2 F60" } });

    GCodeProcessorResult result;
    const std::string gcode = Test::gcode(print, result);

    const PrintEstimatedStatistics::Mode &normal = result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];
    REQUIRE(!normal.layers_times.empty());
    const float first_layer_time = normal.layers_times.front();
    const float start_gcode_time = normal.prepare_time;
    REQUIRE(first_layer_time > 50.f);
    REQUIRE(get_time_dhms(first_layer_time) != get_time_dhms(start_gcode_time));
    CHECK(gcode.find(std::string("; estimated first layer printing time (normal mode) = ") + get_time_dhms(first_layer_time)) != std::string::npos);
}

// Orca #18658: with disable_m73, every pause but the last still got an M73 C line. The formatter that
// writes the time to a pause as a fraction of a minute had no check. Edge has no Test::cube or
// Test::multifilament_config, so this uses the 20 mm cube mesh and full_print_config.
TEST_CASE("Disabling M73 leaves none in G-code with several pauses", "[GCodeProcessor][Regression]")
{
    const bool disable_m73 = GENERATE(false, true);
    CAPTURE(disable_m73);
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", 0.2 }, { "initial_layer_print_height", 0.2 },
        { "machine_pause_gcode", "M601" }, { "disable_m73", disable_m73 },
    });
    Print print;
    Model model;
    init_print({ TestMesh::cube_20x20x20 }, print, model, config);
    CustomGCode::Info &custom = model.plates_custom_gcodes[model.curr_plate_index];
    custom.mode = CustomGCode::SingleExtruder;
    for (const double z : { 5., 10., 15. })
        custom.gcodes.push_back({ z, CustomGCode::PausePrint, 1, "", "" });
    print.apply(model, print.full_print_config());
    const std::string gcode = Test::gcode(print);

    REQUIRE(gcode.find("\nM601\n") != std::string::npos);
    // With M73 enabled, every pause but the last gets an M73 C with a fraction of a minute.
    CHECK((gcode.find("\nM73 C0.") == std::string::npos) == disable_m73);
    CHECK((gcode.find("\nM73 ") == std::string::npos) == disable_m73);
}

// Snapmaker #1083 / #1191: get_last_z_from_gcode used to treat every G0/G1/G2/G3 Z word as
// absolute, so the U1 change-filament lift "G91 / G1 Z1.5 / G90" was stored as Z=1.5. Later
// travel then lost clearance once the layer Z exceeded 1.5 mm (plus Z-hop).
TEST_CASE("get_last_z_from_gcode tracks G90/G91 so a relative lift is not absolute Z", "[GCodeProcessor][get_last_z]")
{
    auto last_z = [](const std::string &gcode, double start_z, double &z) {
        return GCodeProcessor::get_last_z_from_gcode(gcode, z, start_z);
    };

    SECTION("relative lift sequence adds to the starting Z")
    {
        const std::string gcode = "G91\nG1 Z1.5 F1800\nG90\n";
        double            z     = 0.;
        REQUIRE(last_z(gcode, 10.0, z));
        REQUIRE_THAT(z, Catch::Matchers::WithinAbs(11.5, 1e-9));
    }

    SECTION("mixed G90/G91: absolute set, relative add, then another relative add")
    {
        const std::string gcode = "G90\nG1 Z5.0 F600\nG91\nG1 Z1.5 F1800\nG1 Z0.5 F1800\nG90\n";
        double            z     = 0.;
        REQUIRE(last_z(gcode, 2.0, z));
        REQUIRE_THAT(z, Catch::Matchers::WithinAbs(7.0, 1e-9));
    }

    SECTION("G91 then G90 restoring absolute")
    {
        const std::string gcode = "G91\nG1 Z1.5 F1800\nG90\nG1 Z8.0 F600\n";
        double            z     = 0.;
        REQUIRE(last_z(gcode, 10.0, z));
        REQUIRE_THAT(z, Catch::Matchers::WithinAbs(8.0, 1e-9));
    }

    SECTION("absolute G1 Z without G90/G91 still overwrites")
    {
        const std::string gcode = "G1 X10 Y10 Z12.5 F3000\n";
        double            z     = 0.;
        REQUIRE(last_z(gcode, 3.0, z));
        REQUIRE_THAT(z, Catch::Matchers::WithinAbs(12.5, 1e-9));
    }

    SECTION("G-code with no Z move leaves z unchanged")
    {
        const std::string gcode = "G91\nG1 X1 Y1 F3000\nG90\n";
        double            z     = 42.;
        REQUIRE_FALSE(last_z(gcode, 10.0, z));
        REQUIRE_THAT(z, Catch::Matchers::WithinAbs(42., 1e-9));
    }
}

// Ported from OrcaSlicer #18006 (Klipper SAVE/RESTORE_GCODE_STATE in the preview).
namespace {

// Streams G-code through the processor for a Klipper printer and returns its moves.
// Edge: apply_config() then initialize(); no initialize_result_moves().
std::vector<GCodeProcessorResult::MoveVertex> process_klipper_stream(const std::string &gcode)
{
    FullPrintConfig config;
    config.gcode_flavor.value = gcfKlipper;
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("klipper.gcode");
    processor.process_buffer(gcode);
    processor.finalize(false);
    return std::move(processor.result().moves);
}

std::vector<GCodeProcessorResult::MoveVertex> extrusions_of(const std::vector<GCodeProcessorResult::MoveVertex> &moves)
{
    std::vector<GCodeProcessorResult::MoveVertex> extrusions;
    std::copy_if(moves.begin(), moves.end(), std::back_inserter(extrusions),
                 [](const GCodeProcessorResult::MoveVertex &move) { return move.type == EMoveType::Extrude; });
    return extrusions;
}

} // namespace

TEST_CASE("Klipper RESTORE_GCODE_STATE undoes a G92 made after SAVE_GCODE_STATE", "[GCodeProcessor][Regression][Orca18006]")
{
    // GH #17428: start G-code raised Z, saved the state, set Z0 and restored it.
    const std::string name = GENERATE(std::string(), std::string(" NAME=preview_test"));
    INFO("state name '" << name << "'");
    const auto extrusions = extrusions_of(process_klipper_stream("G90\nM83\nG1 Z12 F600\n"
                                                                 "SAVE_GCODE_STATE" + name + "\n"
                                                                 "G92 Z0\n"
                                                                 "RESTORE_GCODE_STATE" + name + "\n"
                                                                 "G1 X10 Y10 Z0.25 F3000\nG1 X30 Y10 E1\n"));
    REQUIRE_FALSE(extrusions.empty());
    CHECK_THAT(extrusions.back().position.z(), Catch::Matchers::WithinAbs(0.25, 1e-5));
}

TEST_CASE("Klipper RESTORE_GCODE_STATE restores only the state with its name", "[GCodeProcessor][Orca18006]")
{
    const auto extrusions = extrusions_of(process_klipper_stream("G90\nM83\nG1 Z12 F600\n"
                                                                 "SAVE_GCODE_STATE NAME=a\n"
                                                                 "G92 Z0\n"
                                                                 "RESTORE_GCODE_STATE NAME=b\n"
                                                                 "G1 X10 Y10 Z0.25 F3000\nG1 X30 Y10 E1\n"));
    REQUIRE_FALSE(extrusions.empty());
    // No state "b" was saved, so the G92 offset stays, as on the printer.
    CHECK_THAT(extrusions.back().position.z(), Catch::Matchers::WithinAbs(12.25, 1e-5));
}

TEST_CASE("Klipper RESTORE_GCODE_STATE reads its name up to a trailing comment", "[GCodeProcessor][Orca18006]")
{
    const auto extrusions = extrusions_of(process_klipper_stream("G90\nM83\nG1 Z12 F600\n"
                                                                 "SAVE_GCODE_STATE NAME=park\n"
                                                                 "G92 Z0\n"
                                                                 "RESTORE_GCODE_STATE NAME=park;back\n"
                                                                 "G1 X10 Y10 Z0.25 F3000\nG1 X30 Y10 E1\n"));
    REQUIRE_FALSE(extrusions.empty());
    // State "park" is restored, so the G92 offset is gone.
    CHECK_THAT(extrusions.back().position.z(), Catch::Matchers::WithinAbs(0.25, 1e-5));
}

TEST_CASE("Klipper RESTORE_GCODE_STATE MOVE=1 travels back to the saved position", "[GCodeProcessor][Orca18006]")
{
    // The state is saved at X20 Y20 Z1 with F3000 (50 mm/s). MOVE_SPEED is in mm/s.
    const bool  with_move_speed = GENERATE(false, true);
    const float travel_speed    = with_move_speed ? 80.f : 50.f;
    CAPTURE(with_move_speed);
    const auto moves = process_klipper_stream(std::string("G90\nM83\nG1 X20 Y20 Z1 F3000\n"
                                                          "SAVE_GCODE_STATE NAME=park\n"
                                                          "G1 X100 Y100 Z5 F6000\n"
                                                          "RESTORE_GCODE_STATE NAME=park MOVE=1") +
                                              (with_move_speed ? " MOVE_SPEED=80" : "") + "\nG91\nG1 X10 E1\n");
    // The restore is the last travel. It ends at the saved position, so the extrusion is drawn from there.
    const auto last_travel = std::find_if(moves.rbegin(), moves.rend(),
                                          [](const GCodeProcessorResult::MoveVertex &move) { return move.type == EMoveType::Travel; });
    REQUIRE(last_travel != moves.rend());
    REQUIRE(last_travel != moves.rbegin());
    const GCodeProcessorResult::MoveVertex &travel    = *last_travel;
    const GCodeProcessorResult::MoveVertex &extrusion = moves.back();
    // Every move after the restore's travel belongs to the extrusion.
    CHECK(std::all_of(moves.rbegin(), last_travel,
                      [](const GCodeProcessorResult::MoveVertex &move) { return move.type == EMoveType::Extrude; }));
    CHECK_THAT(travel.position.x(), Catch::Matchers::WithinAbs(20., 1e-5));
    CHECK_THAT(travel.position.y(), Catch::Matchers::WithinAbs(20., 1e-5));
    CHECK_THAT(travel.position.z(), Catch::Matchers::WithinAbs(1., 1e-5));
    CHECK_THAT(travel.feedrate, Catch::Matchers::WithinAbs(travel_speed, 1e-3));

    // G91 after the restore: the relative move starts from X20 Y20 Z1, at the restored 50 mm/s.
    CHECK(extrusion.type == EMoveType::Extrude);
    CHECK_THAT(extrusion.position.x(), Catch::Matchers::WithinAbs(30., 1e-5));
    CHECK_THAT(extrusion.position.y(), Catch::Matchers::WithinAbs(20., 1e-5));
    CHECK_THAT(extrusion.position.z(), Catch::Matchers::WithinAbs(1., 1e-5));
    CHECK_THAT(extrusion.feedrate, Catch::Matchers::WithinAbs(50., 1e-3));
}

// Ported from OrcaSlicer #18714 (Klipper half only). Edge has no process_VG1; virtual flush
// stays on process_virtual_flush_move / ;VG1. Edge has no initialize_result_moves().
TEST_CASE("Remaining time runs down to the end when arcs follow a move that is not a G1 line", "[GCodeProcessor][ArcFitting][Regression]")
{
    // The M73 lines are placed by counting moves, and an arc counts once per chord. A move the estimate makes
    // up for another command has no G1 line, so counting it would shift every arc after it.
    const auto [flavor, not_g1] = GENERATE(table<GCodeFlavor, std::string>({
        { gcfKlipper, "" },
        { gcfKlipper, "SAVE_GCODE_STATE NAME=park\nG1 X50 Y50 F3000\nRESTORE_GCODE_STATE NAME=park MOVE=1\n" },
    }));
    CAPTURE(not_g1);

    // Half circles with a varying number of straight moves between them, ending with an arc.
    const std::string arc   = "G2 X20 Y0 I10 J0 E1 F1200\n";
    std::string       gcode = "G90\nM83\nG1 X10 Y10 Z0.2 F3000\n" + not_g1 + "G91\n";
    for (int i = 0; i < 60; ++i) {
        gcode += arc;
        for (int line = 0; line < i % 7; ++line)
            gcode += "G1 X-10 E0.5\n";
    }
    gcode += arc;

    const boost::filesystem::path temp = Test::scratch_path();
    const ScopeGuard              remove_temp([&temp] { boost::filesystem::remove(temp); });
    save_string_file(temp, gcode);
    FullPrintConfig config;
    config.gcode_flavor.value = flavor;
    Print           print;
    GCodeProcessor  processor;
    processor.set_print(&print);
    processor.apply_config(config);
    processor.initialize(temp.string());
    processor.process_buffer(gcode);
    processor.finalize(true);

    std::string out;
    load_string_file(temp, out);
    const size_t last = out.rfind("M73 P");
    REQUIRE(last != std::string::npos);
    // The last arc ends the print. The percentage is rounded down.
    CHECK(std::stoi(out.substr(last + 5)) >= 99);
}

// Ported from OrcaSlicer #18391. Nozzle temperatures of the extrusions of Marlin G-code,
// streamed with `filaments` filaments. Edge has no is_imex; T is read as a filament except on Bambu.
namespace {
std::vector<float> extrusion_temperatures(const std::string &gcode, size_t filaments, bool bbl_printer = false,
                                          std::vector<int> tool_filaments = {})
{
    FullPrintConfig config;
    config.gcode_flavor.value = gcfMarlinFirmware;
    config.filament_diameter.values.assign(filaments, 1.75);
    config.filament_map.values.assign(filaments, 1);
    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = bbl_printer;
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("temperature.gcode");
    processor.set_output_tool_filaments(std::move(tool_filaments));
    processor.process_buffer(gcode);
    processor.finalize(false);
    std::vector<float> temperatures;
    for (const GCodeProcessorResult::MoveVertex &move : processor.result().moves) {
        if (move.type == EMoveType::Extrude)
            temperatures.push_back(move.temperature);
    }
    return temperatures;
}

const std::string extrude_once = "G90\nM83\nG1 X10 Y10 Z0.2 F3000\nG1 X20 Y10 E1 F1200\n";
} // namespace

TEST_CASE("Turning off another tool's heater keeps the selected tool's temperature", "[GCodeProcessor][Regression]")
{
    // Start G-code of a single-nozzle printer that heats T0 and switches off a T1 it does not have.
    const std::string off = GENERATE(std::string("M104 S0 T1\n"), std::string("M109 S0 T1\n"), std::string("M109 R0 T1\n"));
    CAPTURE(off);
    const auto temperatures = extrusion_temperatures("M104 S210 T0\n" + off + extrude_once, 1);
    REQUIRE_FALSE(temperatures.empty());
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(210., 1e-3));
}

TEST_CASE("A temperature for the selected tool reaches its filament even when the tool number has no filament", "[GCodeProcessor]")
{
    // A profile that prints its one filament through the right nozzle selects T1 and heats it.
    const auto temperatures = extrusion_temperatures("T1\nM109 T1 S215\n" + extrude_once, 1);
    REQUIRE_FALSE(temperatures.empty());
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(215., 1e-3));
}

TEST_CASE("A temperature set for another tool is the one its filament prints at", "[GCodeProcessor]")
{
    const auto temperatures = extrusion_temperatures("T0\nM104 S200\nM104 S230 T1\n" + extrude_once +
                                                     "T1\nG1 X30 Y10 E1\n", 2);
    REQUIRE(temperatures.size() >= 2);
    CHECK_THAT(temperatures.front(), Catch::Matchers::WithinAbs(200., 1e-3));
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(230., 1e-3));
}

TEST_CASE("A temperature set for another assigned tool reaches that tool's filament", "[GCodeProcessor]")
{
    // Per-nozzle process P4: the G-code names tools. Here tool 1 prints filament 3 and tool 2 prints filament 2.
    const std::string preheated = "T0\nM104 S200\nM104 S230 T1\n" + extrude_once + "T1\nG1 X30 Y10 E1\n";
    const auto temperatures = extrusion_temperatures(preheated, 3, false, {0, 2, 1});
    REQUIRE(temperatures.size() >= 2);
    CHECK_THAT(temperatures.front(), Catch::Matchers::WithinAbs(200., 1e-3));
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(230., 1e-3));
    // The preheat of tool 1 did not reach filament 2, which tool 2 prints.
    const auto later = extrusion_temperatures(preheated + "T2\nM104 S215 T2\nG1 X40 Y10 E1\n", 3, false, {0, 2, 1});
    REQUIRE_FALSE(later.empty());
    CHECK_THAT(later.back(), Catch::Matchers::WithinAbs(215., 1e-3));
}

TEST_CASE("On Bambu printers a temperature's T does not choose the filament", "[GCodeProcessor]")
{
    // Their T numbers physical extruders, which need not match the filament numbers.
    const auto temperatures = extrusion_temperatures("T0\nM104 S220 T1\n" + extrude_once, 2, true);
    REQUIRE_FALSE(temperatures.empty());
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(220., 1e-3));
}

// Nozzle temperatures on Bambu printers with two extruders (H2D, H2C, X2D). filament_map (1-based) says which extruder a
// filament prints with, physical_extruder_map which number M104 / M109 T has for that extruder ("1,0": the first is T1).
// The preview used to show 0 C on the second filament's first layer and the idle nozzle's temperature on the printing one.
namespace {
struct NozzleMaps
{
    size_t           nozzles{2};
    std::vector<int> filament_map;
    std::vector<int> physical_extruder_map{1, 0};
    bool             write_maps{true}; // an opened file only: false leaves both maps out of its settings
};

// The temperature of every printing move as {filament, C}. The G-code is streamed as during an export or opened as a file.
std::vector<std::pair<int, float>> bambu_temperatures(const std::string &gcode, const NozzleMaps &maps, bool load_from_file)
{
    const size_t     filaments       = maps.filament_map.size();
    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = true;

    GCodeProcessor       processor;
    GCodeProcessorResult result;
    if (load_from_file) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(static_cast<unsigned int>(maps.nozzles));
        config.set_num_filaments(static_cast<unsigned int>(filaments));
        config.option<ConfigOptionFloats>("nozzle_diameter")->values = std::vector<double>(maps.nozzles, 0.4);
        config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(filaments, 1.75);
        config.option<ConfigOptionStrings>("filament_colour")->values = std::vector<std::string>(filaments, "#FF0000");
        config.option<ConfigOptionInts>("filament_map", true)->values = maps.filament_map;
        config.option<ConfigOptionInts>("physical_extruder_map", true)->values = maps.physical_extruder_map;
        config.set_deserialize_strict({ { "gcode_flavor", "marlin" } });
        std::string block = "; CONFIG_BLOCK_START\n";
        for (const std::string &key : config.keys())
            if (maps.write_maps || (key != "filament_map" && key != "physical_extruder_map"))
                block += "; " + key + " = " + config.opt_serialize(key) + "\n";
        block += "; CONFIG_BLOCK_END\n";
        const boost::filesystem::path temp = Test::scratch_path();
        const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
        save_string_file(temp, "; generated by OrcaSlicer\n" + gcode + block);
        processor.process_file(temp.string());
    } else {
        FullPrintConfig config;
        config.gcode_flavor.value = gcfMarlinFirmware;
        config.nozzle_diameter.values.assign(maps.nozzles, 0.4);
        config.filament_diameter.values.assign(filaments, 1.75);
        config.filament_map.values          = maps.filament_map;
        config.physical_extruder_map.values = maps.physical_extruder_map;
        processor.apply_config(config);
        processor.initialize("temperature.gcode");
        processor.process_buffer(gcode);
        processor.finalize(false);
    }
    result = processor.extract_result();
    std::vector<std::pair<int, float>> temperatures;
    for (const GCodeProcessorResult::MoveVertex &move : result.moves)
        if (move.type == EMoveType::Extrude && !move.actual_speed_point)
            temperatures.emplace_back(static_cast<int>(move.extruder_id), move.temperature);
    return temperatures;
}

using FilamentTemperatures = std::vector<std::pair<int, float>>;

const std::string bambu_start = "G90\nM83\nT0 H-1\nM109 S230\nG1 X10 Y10 Z0.2 F3000\n";
// One printing move of 10 mm to `x`.
std::string print_to(int x) { return "G1 X" + std::to_string(x) + " Y10 E1 F1200\n"; }
} // namespace

TEST_CASE("The second filament of a two-extruder Bambu printer has its own temperature on the first layer", "[GCodeProcessor][BambuTemperature][Regression]")
{
    const bool load_from_file = GENERATE(false, true);
    // The change template names the temperature only in this comment, here also indented and followed by text.
    const std::string wait = GENERATE(std::string(";VM109 S215\n"), std::string("  ;VM109 S215 ; wait\n"), std::string(";VM104 S215\n"));
    CAPTURE(load_from_file, wait);
    const FilamentTemperatures expected{ { 0, 230.f }, { 1, 215.f }, { 0, 230.f } };
    CHECK(bambu_temperatures(bambu_start + print_to(20) + "T1 H-1\n" + wait + print_to(30) + "T0 H-1\n;VM109 S230\n" + print_to(40),
                             { 2, { 1, 2 } }, load_from_file) == expected);
}

TEST_CASE("Pre-heat and pre-cool lines for the other nozzle do not change the printing filament's temperature", "[GCodeProcessor][BambuTemperature][Regression]")
{
    const bool load_from_file = GENERATE(false, true);
    CAPTURE(load_from_file);
    // Filament 1 prints with T1, filament 2 with T0, as on the H2C and H2D.
    const std::string gcode = bambu_start + "M104 T0 S25 N0 C ;Multi extruder pre cooling\n" + print_to(20) +
                              "M104 T0 S215 N0 W ;Multi extruder pre heating\n" + print_to(30) +
                              "M104 T1 S151 N0 C ;Multi extruder pre cooling\n" + // the nozzle that prints: its last moves
                              print_to(40) + "T1 H-1\n;VM109 S215\n" + print_to(50) +
                              "M104 T1 S230 N0 W ;Multi extruder pre heating\n" + print_to(60) + "T0 H-1\n" + print_to(70);
    const FilamentTemperatures expected{ { 0, 230.f }, { 0, 230.f }, { 0, 151.f }, { 1, 215.f }, { 1, 215.f }, { 0, 230.f } };
    CHECK(bambu_temperatures(gcode, { 2, { 1, 2 } }, load_from_file) == expected);
}

TEST_CASE("Filaments that share a nozzle share its temperature", "[GCodeProcessor][BambuTemperature]")
{
    const bool load_from_file = GENERATE(false, true);
    CAPTURE(load_from_file);
    // Filaments 2 and 3 print with T0. A pre-heat of T0 reaches both, one of T1 neither.
    const std::string gcode = bambu_start + "M104 T0 S220 N0 W\n" + print_to(20) + "T2 H-1\n" + print_to(30) + "M104 T1 S140 N0 C\n" +
                              print_to(40) + "T1 H-1\n" + print_to(50) + ";VM109 S205\n" + print_to(60);
    const FilamentTemperatures expected{ { 0, 230.f }, { 2, 220.f }, { 2, 220.f }, { 1, 220.f }, { 1, 205.f } };
    CHECK(bambu_temperatures(gcode, { 2, { 1, 2, 2 } }, load_from_file) == expected);
}

TEST_CASE("A temperature for a filament's rack hotend reaches that filament", "[GCodeProcessor][BambuTemperature]")
{
    // H3C: one extruder, "I" is the filament.
    const bool load_from_file = GENERATE(false, true);
    CAPTURE(load_from_file);
    const std::string gcode = bambu_start + "M104 I1 S220 N0 W ;Multi extruder pre heating\n" + print_to(20) + "T1\n" + print_to(30) +
                              "M104 I0 S90 N0 C\nM104 I7 S50\n" + print_to(40);
    const FilamentTemperatures expected{ { 0, 230.f }, { 1, 220.f }, { 1, 220.f } };
    CHECK(bambu_temperatures(gcode, { 1, { 1, 1 }, { 0 } }, load_from_file) == expected);
}

TEST_CASE("Without usable nozzle maps a Bambu temperature is the printing filament's as before", "[GCodeProcessor][BambuTemperature]")
{
    const std::string gcode = bambu_start + "M104 T0 S220\n" + print_to(20);
    const FilamentTemperatures expected{ { 0, 220.f } };
    // An opened file whose settings lack both maps.
    CHECK(bambu_temperatures(gcode, { 2, { 1, 2 }, { 1, 0 }, false }, true) == expected);
    const bool load_from_file = GENERATE(false, true);
    CAPTURE(load_from_file);
    CHECK(bambu_temperatures(gcode, { 2, { 1, 2 }, { 0 } }, load_from_file) == expected);
    CHECK(bambu_temperatures(gcode, { 2, { 1, 3 } }, load_from_file) == expected);
    // One extruder (X1C, P1S, A1).
    CHECK(bambu_temperatures(gcode, { 1, { 1, 1 }, { 0 } }, load_from_file) == expected);
}

TEST_CASE("A filament change of a single-extruder Bambu printer keeps its temperatures", "[GCodeProcessor][BambuTemperature]")
{
    // X1C, P1S, A1: the change template waits with a real M109 after the T line.
    const bool load_from_file = GENERATE(false, true);
    CAPTURE(load_from_file);
    const std::string gcode = bambu_start + print_to(20) + "M104 S250\nT1\nM109 S250\nM109 S215\n" + print_to(30) + "T0\nM109 S230\n" + print_to(40);
    const FilamentTemperatures expected{ { 0, 230.f }, { 1, 215.f }, { 0, 230.f } };
    CHECK(bambu_temperatures(gcode, { 1, { 1, 1 }, { 0 } }, load_from_file) == expected);
}

TEST_CASE("Other printers do not read the Bambu temperature comment", "[GCodeProcessor][BambuTemperature]")
{
    const auto temperatures = extrusion_temperatures("T0\nM104 S200\n;VM109 S230\nM104 I0 S210 T1\n" + extrude_once, 2);
    REQUIRE_FALSE(temperatures.empty());
    CHECK_THAT(temperatures.back(), Catch::Matchers::WithinAbs(200., 1e-3));
}

// Ported from OrcaSlicer #17993 (tag part; Edge reads ";VG1" as a tag in process_tags()).
namespace {

struct VirtualFlushEstimate
{
    double time;
    double flush;
};

// The estimate of G-code with a virtual flush whose lines are indented by `indent`, as in a custom G-code
// {if} block, streamed through the processor as an export does or loaded from a .gcode file.
VirtualFlushEstimate estimate_virtual_flush(const std::string &indent, bool load_from_file)
{
    const std::string gcode = "M83\nG90\nT0\nG1 X10 Y10 Z0.2 F3000\nG1 X20 Y10 E1 F1200\n" +
                              indent + "; VFLUSH_START\n" +
                              indent + ";VG1 E4 F200\n" +
                              indent + "; VFLUSH_END\n" +
                              "G1 X30 Y10 E1 F1200\n";
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(1);
    config.set_num_filaments(1);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75 };
    config.set_deserialize_strict({ { "gcode_flavor", "marlin" } });

    GCodeProcessor::s_IsBBLPrinter = true;
    GCodeProcessor processor;
    GCodeProcessorResult result;
    if (load_from_file) {
        std::string block = "; CONFIG_BLOCK_START\n";
        for (const std::string &key : config.keys())
            block += "; " + key + " = " + config.opt_serialize(key) + "\n";
        block += "; CONFIG_BLOCK_END\n";
        const boost::filesystem::path temp = Test::scratch_path();
        const ScopeGuard remove_temp([&temp] { boost::filesystem::remove(temp); });
        save_string_file(temp, "; generated by OrcaSlicer\n" + gcode + block);
        processor.process_file(temp.string());
        result = processor.extract_result();
    } else {
        // The DynamicPrintConfig overload is private (it is the file loader's); an export streams with a PrintConfig.
        FullPrintConfig full_config;
        full_config.apply(config, true);
        processor.apply_config(full_config);
        processor.initialize("stream.gcode");
        processor.process_buffer(gcode);
        processor.finalize(false);
        result = processor.extract_result();
    }
    double flush = 0.;
    for (const auto &[filament, volume] : result.print_statistics.flush_per_filament)
        flush += volume;
    return { double(result.print_statistics.modes[size_t(PrintEstimatedStatistics::ETimeMode::Normal)].time), flush };
}

} // namespace

TEST_CASE("Indented virtual commands and tags count in the estimate like unindented ones", "[GCodeProcessor][Regression]")
{
    const bool was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });

    const bool        load_from_file = GENERATE(false, true);
    const std::string indent         = GENERATE(std::string("  "), std::string("\t"));
    CAPTURE(load_from_file, indent.size());

    const VirtualFlushEstimate flat     = estimate_virtual_flush("", load_from_file);
    const VirtualFlushEstimate indented = estimate_virtual_flush(indent, load_from_file);
    // The ";VG1 E4" inside the VFLUSH markers flushes 4 mm of the 1.75 mm filament.
    CHECK_THAT(flat.flush, Catch::Matchers::WithinRel(PI * 0.875 * 0.875 * 4., 1e-4));
    CHECK_THAT(indented.flush, Catch::Matchers::WithinRel(flat.flush, 1e-6));
    CHECK_THAT(indented.time, Catch::Matchers::WithinRel(flat.time, 1e-6));
}

// Ported from OrcaSlicer #18260. Test names omit commas (Catch2 / Edge rule).
TEST_CASE("SEMM Type 2 wipe tower cooling stamping and load moves do not inflate tower filament statistics", "[GCodeProcessor][WipeTower][Regression]")
{
    FullPrintConfig config;
    config.gcode_flavor.value                   = gcfMarlinFirmware;
    config.single_extruder_multi_material.value = true;
    config.enable_prime_tower.value             = true;
    config.wipe_tower_type.value                = WipeTowerType::Type2;
    config.enable_filament_ramming.value        = true;
    config.parking_pos_retraction.value         = 84.0;
    config.extra_loading_move.value             = -52.0;
    config.filament_diameter.values             = {1.75, 1.75};
    config.filament_density.values              = {1.24, 1.24};
    config.filament_colour.values               = {"#FF0000", "#00FF00"};
    config.filament_type.values                 = {"PLA", "PLA"};
    config.filament_cost.values                 = {20.0, 20.0};
    config.filament_map.values                  = {1, 1};
    config.nozzle_diameter.values               = {0.4};
    config.nozzle_volume.value                  = 0.0;

    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = false;

    const std::string role        = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role);
    const std::string tower_start = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_Start) + "\n";
    const std::string tower_end   = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End) + "\n";

    // MK4 MMU3-style relative-E sequence:
    // - T0 loads 32 mm (parking 84 + extra_loading -52), extrudes 5 mm on model.
    // - Wipe tower: 3 mm ramming, -55 mm unload, 2x cooling (+/-20 mm), stamping (+50/+5/-55 mm), -29 mm park.
    // - T1 loads 32 mm (6.4 + 22.4 + 3.2 mm), wipes 10 mm on tower.
    const std::string gcode =
        "G90\nM83\n"
        "T0\n"
        "G1 E32 F1000\n" +
        role + ExtrusionEntity::role_to_string(erExternalPerimeter) + "\n"
        "G1 X10 Y10 Z0.2 F6000\n"
        "G1 X20 Y10 E5 F1800\n" +
        tower_start +
        role + ExtrusionEntity::role_to_string(erWipeTower) + "\n"
        "G1 X40 Y10 E3 F1800\n"
        "G1 E-55 F4200\n"
        "G1 X60 Y10 E20 F1200\n"
        "G1 X40 Y10 E-20 F1200\n"
        "G1 X60 Y10 E50 F1200\n"
        "G1 X40 Y10 E5 F6000\n"
        "G1 E-55 F4200\n"
        "G1 X60 Y10 E20 F1200\n"
        "G1 X40 Y10 E-20 F1200\n"
        "G1 E-29 F4200\n"
        "T1\n"
        "; CP TOOLCHANGE LOAD\n"
        "G1 E6.4 F1000\n"
        "G1 X60 Y10 E22.4 F1800\n"
        "G1 X40 Y10 E3.2 F300\n"
        "; CP TOOLCHANGE WIPE\n"
        "G1 X60 Y10 E10 F1800\n" +
        tower_end;

    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("tower-filament.gcode");
    processor.process_buffer(gcode);
    processor.finalize(false);
    const auto &stats = processor.result().print_statistics;

    const double area = PI * 0.875 * 0.875;
    REQUIRE(stats.model_volumes_per_extruder.count(0) == 1);
    REQUIRE(stats.wipe_tower_volumes_per_extruder.count(0) == 1);
    REQUIRE(stats.wipe_tower_volumes_per_extruder.count(1) == 1);
    CHECK_THAT(stats.model_volumes_per_extruder.at(0), Catch::Matchers::WithinRel(area * 5.0, 1e-4));
    CHECK_THAT(stats.wipe_tower_volumes_per_extruder.at(0), Catch::Matchers::WithinRel(area * 3.0, 1e-4));
    CHECK_THAT(stats.wipe_tower_volumes_per_extruder.at(1), Catch::Matchers::WithinRel(area * 10.0, 1e-4));
    CHECK_THAT(stats.total_volumes_per_extruder.at(0), Catch::Matchers::WithinRel(area * 8.0, 1e-4));
    CHECK_THAT(stats.total_volumes_per_extruder.at(1), Catch::Matchers::WithinRel(area * 10.0, 1e-4));
}

TEST_CASE("Retraction-aware filament tracking stays disabled for Bambu printers", "[GCodeProcessor][WipeTower]")
{
    FullPrintConfig config;
    config.gcode_flavor.value                   = gcfMarlinFirmware;
    config.single_extruder_multi_material.value = true;
    config.enable_prime_tower.value             = true;
    config.enable_filament_ramming.value        = true;
    config.parking_pos_retraction.value         = 92.0;
    config.extra_loading_move.value             = -2.0;
    config.filament_diameter.values             = {1.75, 1.75};
    config.filament_density.values              = {1.24, 1.24};
    config.filament_colour.values               = {"#FF0000", "#00FF00"};
    config.filament_type.values                 = {"PLA", "PLA"};
    config.filament_cost.values                 = {20.0, 20.0};
    config.filament_map.values                  = {1, 1};

    const bool       was_bbl_printer = GCodeProcessor::s_IsBBLPrinter;
    const ScopeGuard restore_bbl_printer([was_bbl_printer] { GCodeProcessor::s_IsBBLPrinter = was_bbl_printer; });
    GCodeProcessor::s_IsBBLPrinter = true;

    const std::string gcode =
        "G90\nM83\n"
        "T0\n"
        "; FEATURE: Outer wall\n"
        "G1 X10 Y10 Z0.2 F6000\n"
        "G1 X20 Y10 E5 F1800\n";

    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("bbl-filament.gcode");
    processor.process_buffer(gcode);
    processor.finalize(false);
    const double area = PI * 0.875 * 0.875;
    REQUIRE(processor.result().print_statistics.model_volumes_per_extruder.count(0) == 1);
    CHECK_THAT(processor.result().print_statistics.model_volumes_per_extruder.at(0), Catch::Matchers::WithinRel(area * 5.0, 1e-4));
}
