#include <catch2/catch.hpp>

#include "libslic3r/BambuDualNozzleSync.hpp"
#include "libslic3r/BambuExtruderMap.hpp"
#include "libslic3r/BambuNozzleMappingRequest.hpp"
#include "libslic3r/NozzleOverride.hpp"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <utility>

using namespace Slic3r;
using namespace Slic3r::DualNozzleSync;

namespace {

// Mock printer reports. Physical extruder 0 is the main (right) extruder; the H2C/H2D profiles
// carry physical_extruder_map [1, 0].
const std::vector<int> H2_MAP{ 1, 0 };

Tray tray(int ams, int slot, const char *color, const char *type = "PLA", const char *id = "PMPL07")
{
    return Tray{ ams, slot, color, type, id };
}

PrinterNozzle nozzle(int pos, const char *dia = "0.4", NozzleVolumeType v = nvtStandard, bool normal = true)
{
    PrinterNozzle n;
    n.pos      = pos;
    n.diameter = dia;
    n.volume   = v;
    n.normal   = normal;
    n.wear     = 0;
    return n;
}

// A dual-nozzle H2C ("Workshop H2C", 2026-09-23): a one-slot AMS HT on the left, two four-slot AMS on the
// right, 0.4 standard nozzles on both extruders and five more in the right extruder's rack.
PrinterState h2c_state()
{
    PrinterState s;
    s.dev_id                = "31B00C000000001";
    s.dev_name              = "Workshop H2C";
    s.printer_type          = "O1C2";
    s.has_report            = true;
    s.physical_extruder_map = H2_MAP;
    s.ams.push_back({ 128, 1, 1, { tray(128, 0, "057748FF") } });
    s.ams.push_back({ 0, 0, 4, { tray(0, 0, "FFFFFFFF"), tray(0, 1, "0D6284FF"), tray(0, 2, "DE4343FF"), tray(0, 3, "FFF144FF") } });
    s.ams.push_back({ 1, 0, 4, { tray(1, 0, "000000FF"), tray(1, 1, "9B9EA0FF"), tray(1, 2, "AE835BFF"), tray(1, 3, "56B7E6FF") } });
    s.nozzles = { nozzle(0), nozzle(1) };
    for (int n = 0; n < 5; ++n)
        s.nozzles.push_back(nozzle(0x10 + n));
    return s;
}

// An H2D with one four-slot AMS on each extruder, standard left / high flow right.
PrinterState h2d_state()
{
    PrinterState s;
    s.dev_id                = "0948AD000000001";
    s.printer_type          = "O1D";
    s.has_report            = true;
    s.physical_extruder_map = H2_MAP;
    s.ams.push_back({ 0, 0, 4, { tray(0, 0, "161616FF"), tray(0, 1, "FFFFFFFF") } });
    s.ams.push_back({ 1, 1, 4, { tray(1, 0, "898989FF"), tray(1, 2, "FF0000FF") } });
    s.nozzles = { nozzle(0, "0.4", nvtHighFlow), nozzle(1) };
    return s;
}

// The reference project (h2c_wrongextruder_*.3mf): ten filaments, plate 4 uses 4, 8 and 10.
const std::vector<std::string> PROJECT_COLOURS{ "#FFFFFF", "#000000", "#DE4343", "#F7D959", "#0078BF",
                                                "#56B7E6", "#AE835B", "#042F56", "#9B9EA0", "#5D989E" };

std::vector<ProjectFilament> plate4_used()
{
    std::vector<ProjectFilament> used;
    for (int idx : { 3, 7, 9 })
        used.push_back({ idx, PROJECT_COLOURS[size_t(idx)], "PLA", "PMPL07" });
    return used;
}

} // namespace

TEST_CASE("Sync writes extruder_ams_count in Bambu Studio's format", "[DualNozzleSync]")
{
    // h2c_wrongextruder_bambu_manual.gcode.3mf project_settings: ["1#1|4#0", "1#0|4#2"].
    CHECK(extruder_ams_count_strings(h2c_state(), 2) == std::vector<std::string>{ "1#1|4#0", "1#0|4#2" });
    CHECK(extruder_ams_count_strings(h2d_state(), 2) == std::vector<std::string>{ "1#0|4#1", "1#0|4#1" });

    // External spool holders are not AMS units.
    PrinterState s = h2c_state();
    s.ams.push_back({ 254, 0, 1, { tray(254, 0, "FFFFFFFF") } });
    CHECK(extruder_ams_count_strings(s, 2) == std::vector<std::string>{ "1#1|4#0", "1#0|4#2" });

    // Without the profile's map the report's physical ids would be read as logical ones and the
    // two sides swapped - the bug #111 fixed in the slice path.
    s.physical_extruder_map.clear();
    CHECK(extruder_ams_count_strings(s, 2) == std::vector<std::string>{ "1#0|4#2", "1#1|4#0" });
}

TEST_CASE("Sync writes extruder_nozzle_stats from the extruder nozzles and the rack", "[DualNozzleSync]")
{
    // Bambu manual file: ["Standard#1", "Standard#6"].
    CHECK(extruder_nozzle_stats_strings(h2c_state(), 2, { 0.4, 0.4 }) == std::vector<std::string>{ "Standard#1", "Standard#6" });
    CHECK(extruder_nozzle_stats_strings(h2d_state(), 2, { 0.4, 0.4 }) == std::vector<std::string>{ "Standard#1", "High Flow#1" });

    // An abnormal rack nozzle, or one of another diameter, is not usable for this slice.
    PrinterState s = h2c_state();
    s.nozzles[2].normal   = false;
    s.nozzles[3].diameter = "0.6";
    CHECK(extruder_nozzle_stats_strings(s, 2, { 0.4, 0.4 }) == std::vector<std::string>{ "Standard#1", "Standard#4" });
    // A high flow nozzle in the rack makes a two-type entry, sorted as Bambu's map sorts it.
    s.nozzles[4].volume = nvtHighFlow;
    CHECK(extruder_nozzle_stats_strings(s, 2, { 0.4, 0.4 }) == std::vector<std::string>{ "Standard#1", "Standard#3|High Flow#1" });

    // The strings parse back with the slicer's own reader.
    const auto parsed = get_extruder_nozzle_stats({ "Standard#1", "Standard#6" });
    REQUIRE(parsed.size() == 2);
    CHECK(parsed[1].at(nvtStandard) == 6);
    const auto ams = get_extruder_ams_count({ "1#1|4#0", "1#0|4#2" });
    REQUIRE(ams.size() == 2);
    CHECK(ams[0].at(1) == 1);
    CHECK(ams[1].at(4) == 2);
}

TEST_CASE("State fingerprint follows what matters and ignores report noise", "[DualNozzleSync]")
{
    const PrinterState a = h2c_state();
    PrinterState       b = h2c_state();
    CHECK(state_fingerprint(a) == state_fingerprint(b));
    // Colour spelling does not matter.
    b.ams[1].trays[0].color = "#ffffff";
    CHECK(state_fingerprint(a) == state_fingerprint(b));
    // A spool swapped for another colour does.
    b.ams[1].trays[0].color = "00FF00FF";
    CHECK(state_fingerprint(a) != state_fingerprint(b));
    // So does a removed rack nozzle, or another printer.
    PrinterState c = h2c_state();
    c.nozzles.pop_back();
    CHECK(state_fingerprint(a) != state_fingerprint(c));
    PrinterState d = h2c_state();
    d.dev_id = "other";
    CHECK(state_fingerprint(a) != state_fingerprint(d));
    // No report: no fingerprint.
    PrinterState off;
    CHECK(state_fingerprint(off).empty());
}

TEST_CASE("H2C nozzles moving between the hotend and the rack do not invalidate a slice", "[DualNozzleSync]")
{
    // The H2C picks rack nozzles up during a print and parks the one it held: the report then lists
    // the same nozzles at other positions, in another order.
    PrinterState a = h2c_state();
    a.nozzles[0].volume = nvtHighFlow; // the right hotend holds a high flow nozzle
    PrinterState b = a;
    std::swap(b.nozzles[0].pos, b.nozzles[4].pos); // ...which is now parked in rack slot 2
    std::reverse(b.nozzles.begin(), b.nozzles.end());
    CHECK(state_fingerprint(a) == state_fingerprint(b));
    CHECK_FALSE(slice_invalidated_by(a.dev_id, state_fingerprint(a), b));
    CHECK(extruder_nozzle_stats_strings(a, 2, { 0.4, 0.4 }) == extruder_nozzle_stats_strings(b, 2, { 0.4, 0.4 }));

    // A nozzle of another flow type or diameter is a real change.
    PrinterState c = a;
    c.nozzles[5].volume = nvtHighFlow;
    CHECK(slice_invalidated_by(a.dev_id, state_fingerprint(a), c));
    PrinterState d = a;
    d.nozzles[6].diameter = "0.6";
    CHECK(slice_invalidated_by(a.dev_id, state_fingerprint(a), d));
    // Moving a nozzle to the other extruder is too (H2D: the two hotends swap flow types).
    const PrinterState h2d = h2d_state();
    PrinterState       h2d_swapped = h2d;
    std::swap(h2d_swapped.nozzles[0].volume, h2d_swapped.nozzles[1].volume);
    CHECK(slice_invalidated_by(h2d.dev_id, state_fingerprint(h2d), h2d_swapped));
    // An unchanged H2D report is not.
    CHECK_FALSE(slice_invalidated_by(h2d.dev_id, state_fingerprint(h2d), h2d_state()));
}

TEST_CASE("Manual grouping 10 left, 4 and 8 right gives Bambu's filament_maps", "[DualNozzleSync]")
{
    const PrinterState s    = h2c_state();
    const auto         used = plate4_used();

    // What the user drags in the dialog, starting from a project map of all-right.
    Arrangement arr;
    arr.filament_map.assign(10, 2);
    arr.filament_map[9] = 1;
    arr.trays[3]        = { 0, 3 };
    arr.trays[7]        = { 0, 1 };
    arr.trays[9]        = { 128, 0 };
    // h2c_wrongextruder_bambu_manual.gcode.3mf, plate 4: filament_map_mode Manual,
    // filament_maps "2 2 2 2 2 2 2 2 2 1".
    CHECK(arr.filament_map == std::vector<int>{ 2, 2, 2, 2, 2, 2, 2, 2, 2, 1 });
    CHECK(validate_arrangement(arr, s, used, 2, { 0.4, 0.4 }).empty());

    // Moving F10 back to the right while its tray stays the left AMS HT is flagged.
    arr.filament_map[9] = 2;
    const auto issues = validate_arrangement(arr, s, used, 2, { 0.4, 0.4 });
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].kind == Issue::Kind::TrayOnOtherExtruder);
    CHECK(issues[0].filament == 9);

    // A tray that is not loaded any more.
    arr.filament_map[9] = 1;
    arr.trays[9]        = { 129, 0 };
    const auto missing = validate_arrangement(arr, s, used, 2, { 0.4, 0.4 });
    REQUIRE(missing.size() == 1);
    CHECK(missing[0].kind == Issue::Kind::TrayMissing);

    // A side with no usable nozzle.
    PrinterState no_left = s;
    no_left.nozzles.erase(no_left.nozzles.begin() + 1); // pos 1 = the left extruder's nozzle
    arr.trays[9] = { 128, 0 };
    const auto no_nozzle = validate_arrangement(arr, no_left, used, 2, { 0.4, 0.4 });
    REQUIRE(no_nozzle.size() == 1);
    CHECK(no_nozzle[0].kind == Issue::Kind::NoNozzleOnExtruder);
    CHECK(no_nozzle[0].extruder == 0);
    CHECK_FALSE(no_nozzle[0].blocking());
    CHECK(issues[0].blocking()); // a slot that feeds the other extruder still stops the slice
}

// ---- A nozzle of another size than the project's (owner hand test 2026-12-30) --------------------------------------------------

namespace {

// The H2D of h2d_state() with a 0.4 on the left and a 0.2 on the right, for a project with 0.2 on both; filaments 1 and 2 on the
// left from its own AMS, filament 3 on the right.
const std::vector<double> SIZE_02{ 0.2, 0.2 };

PrinterState h2d_other_left()
{
    PrinterState s = h2d_state();
    s.nozzles      = { nozzle(0, "0.2"), nozzle(1, "0.4") };
    return s;
}

std::vector<ProjectFilament> left_right_used() { return { { 0, "#898989", "PLA", "" }, { 1, "#FF0000", "PLA", "" }, { 2, "#161616", "PLA", "" } }; }

Arrangement left_right_arrangement()
{
    Arrangement arr;
    arr.filament_map = { 1, 1, 2 };
    arr.trays        = { { 0, { 1, 0 } }, { 1, { 1, 2 } }, { 2, { 0, 0 } } };
    return arr;
}

Confirmation confirmed(const PrinterState &s, const Arrangement &arr, const std::vector<ProjectFilament> &used)
{
    Confirmation c;
    c.dev_id       = s.dev_id;
    c.state_fp     = state_fingerprint(s);
    c.filaments_fp = filaments_fingerprint(used);
    c.filament_map = arr.filament_map;
    c.trays        = arr.trays;
    c.synced       = true;
    return c;
}

} // namespace

TEST_CASE("A nozzle of another size warns in the arrangement and names both sizes", "[DualNozzleSync][NozzleShortfall]")
{
    const Arrangement arr  = left_right_arrangement();
    const auto        used = left_right_used();
    const auto        only = [&](const PrinterState &s) {
        const auto issues = validate_arrangement(arr, s, used, 2, SIZE_02);
        REQUIRE(issues.size() == 1);
        CHECK(issues[0].kind == Issue::Kind::NoNozzleOnExtruder);
        CHECK(issues[0].extruder == 0);
        CHECK_FALSE(issues[0].blocking());
        return issues[0].nozzle;
    };
    PrinterState s = h2d_other_left();
    CHECK(nozzle_shortfall_text(only(s)) == "The left extruder has a 0.4 mm nozzle, this project uses 0.2 mm. Change it before you print.");
    CHECK(nozzle_shortfall_label(only(s)) == "has 0.4 mm, needs 0.2 mm");
    CHECK_FALSE(nozzle_shortfall(s, 1, SIZE_02).has_value());

    // The report names no size: the 0.4 it stands in with is not told as a fact.
    s.nozzles[1].size_reported = false;
    CHECK(nozzle_shortfall_text(only(s)) ==
          "The printer reports no nozzle size for the left extruder. This project uses 0.2 mm: check the nozzle before you print.");
    CHECK(nozzle_shortfall_label(only(s)) == "no usable nozzle");
    // The same with no nozzle on that extruder.
    s.nozzles.pop_back();
    CHECK(nozzle_shortfall_text(only(s)).find("reports no nozzle size for the left extruder") != std::string::npos);
    // The right size, but reported as not usable.
    s.nozzles.push_back(nozzle(1, "0.2", nvtStandard, false));
    CHECK(nozzle_shortfall_text(only(s)) == "The left extruder has no usable nozzle. Check it before you print.");
    // No nozzle in the report at all: nothing to compare, as at send time.
    s.nozzles.clear();
    CHECK(validate_arrangement(arr, s, used, 2, SIZE_02).empty());

    // An extruder that takes its nozzles from a rack.
    const auto h2c = nozzle_shortfall(h2c_state(), 1, SIZE_02);
    REQUIRE(h2c.has_value());
    CHECK(nozzle_shortfall_text(*h2c) ==
          "The right extruder and its rack have no usable 0.2 mm nozzle, which this project uses. Add one before you print.");
    CHECK(h2c->sizes == std::vector<double>{ 0.4 });

    // A slot that feeds the other extruder still blocks, beside the warning.
    Arrangement crossed      = arr;
    crossed.filament_map[2]  = 1;
    const auto crossed_issues = validate_arrangement(crossed, h2d_other_left(), used, 2, SIZE_02);
    CHECK(std::count_if(crossed_issues.begin(), crossed_issues.end(), [](const Issue &i) { return i.blocking(); }) == 1);
}

TEST_CASE("Confirming an arrangement for another nozzle size does not answer the send step", "[DualNozzleSync][NozzleShortfall]")
{
    const PrinterState s    = h2d_other_left();
    const auto         used = left_right_used();
    const Arrangement  arr  = left_right_arrangement();
    REQUIRE(needs_confirmation(confirmed(s, arr, used), s, used, arr.filament_map, SIZE_02) == ConfirmReason::None);

    // What every send (window, phone, multi-printer, Work List) asks: the job's sizes against the reported ones.
    const std::vector<size_t> extruders = extruders_of_used_filaments({ 1, 2, 3 }, arr.filament_map, 2);
    const SendNozzleCheck     h2d       = check_send_nozzles(SIZE_02, reported_available_nozzle_sizes(s, 2), extruders, false);
    CHECK(h2d.level == SendNozzleCheck::Level::Warn);
    REQUIRE(h2d.sizes.size() == 1);
    CHECK(h2d.sizes[0].tool == 0);
    CHECK(h2d.sizes[0].reported == Approx(0.4));
    // The same sizes as in the arrangement window.
    CHECK(nozzle_shortfall(s, 0, SIZE_02)->sizes == std::vector<double>{ h2d.sizes[0].reported });

    // An H2C whose rack has no such nozzle is refused.
    const SendNozzleCheck h2c = check_send_nozzles({ 0.4, 0.2 }, reported_available_nozzle_sizes(h2c_state(), 2), { 0, 1 }, true);
    CHECK(h2c.level == SendNozzleCheck::Level::Refuse);
}

TEST_CASE("Mounting the project's nozzle keeps the confirmation and the slice", "[DualNozzleSync][NozzleShortfall]")
{
    const PrinterState before = h2d_other_left();
    const auto         used   = left_right_used();
    const Arrangement  arr    = left_right_arrangement();
    const Confirmation c      = confirmed(before, arr, used);
    const auto         reason = [&](const PrinterState &s) { return needs_confirmation(c, s, used, arr.filament_map, SIZE_02); };
    const auto         stale  = [&](const PrinterState &s) { return slice_invalidated_by(c.dev_id, c.state_fp, s, SIZE_02); };

    PrinterState mounted        = before;
    mounted.nozzles[1].diameter = "0.2";
    CHECK(validate_arrangement(arr, mounted, used, 2, SIZE_02).empty()); // the warning is gone
    CHECK(reason(mounted) == ConfirmReason::None);
    CHECK_FALSE(stale(mounted));
    // Without the project's sizes any change asks again, as before.
    CHECK(slice_invalidated_by(c.dev_id, c.state_fp, mounted));

    SECTION("a third size")
    {
        mounted.nozzles[1].diameter = "0.6";
        CHECK(reason(mounted) == ConfirmReason::PrinterStateChanged);
        CHECK(stale(mounted));
    }
    SECTION("another flow type")
    {
        mounted.nozzles[1].volume = nvtHighFlow;
        CHECK(reason(mounted) == ConfirmReason::PrinterStateChanged);
        CHECK(stale(mounted));
    }
    SECTION("a spool changed as well")
    {
        mounted.ams[1].trays[0].color = "00FF00FF";
        CHECK(reason(mounted) == ConfirmReason::PrinterStateChanged);
        CHECK(stale(mounted));
    }
    SECTION("the right nozzle taken off again after a confirmation without a warning")
    {
        const Confirmation good = confirmed(mounted, arr, used);
        CHECK(needs_confirmation(good, before, used, arr.filament_map, SIZE_02) == ConfirmReason::PrinterStateChanged);
        CHECK(slice_invalidated_by(good.dev_id, good.state_fp, before, SIZE_02));
    }
    SECTION("a rack nozzle counts for the grouping, so it asks")
    {
        const PrinterState rack = h2c_state();
        PrinterState       more = rack;
        more.nozzles[3].diameter = "0.2";
        CHECK(slice_invalidated_by(rack.dev_id, state_fingerprint(rack), more, SIZE_02));
    }
}

TEST_CASE("Auto prefers the extruder that has the project's nozzle when its spool matches too", "[DualNozzleSync][NozzleShortfall]")
{
    // The same black on both sides, a red only on the left (which has a 0.4, the project uses 0.2).
    PrinterState s = h2d_other_left();
    s.ams[1].trays[0].color = "161616FF";
    const std::vector<ProjectFilament> used{ { 0, "#161616", "PLA", "" }, { 1, "#FF0000", "PLA", "" } };
    const Arrangement arr = propose_arrangement(s, used, 2, { 1, 1 }, {}, SIZE_02);
    CHECK(arr.filament_map == std::vector<int>{ 2, 1 });
    CHECK(arr.trays.at(0) == TrayRef{ 0, 0 });
    CHECK(arr.trays.at(1) == TrayRef{ 1, 2 }); // the only red spool stays the pick
    // The nozzles the other way round.
    std::swap(s.nozzles[0].diameter, s.nozzles[1].diameter);
    CHECK(propose_arrangement(s, used, 2, { 2, 2 }, {}, SIZE_02).filament_map == std::vector<int>{ 1, 1 });
    // Both have it, or neither: by colour alone, as before.
    for (const char *size : { "0.2", "0.4" }) {
        s.nozzles[0].diameter = s.nozzles[1].diameter = size;
        const Arrangement plain = propose_arrangement(s, used, 2, { 1, 1 });
        const Arrangement sized = propose_arrangement(s, used, 2, { 1, 1 }, {}, SIZE_02);
        CHECK(sized.filament_map == plain.filament_map);
        CHECK(sized.trays == plain.trays);
    }
}

TEST_CASE("The project never says an extruder without a rack has no nozzle", "[DualNozzleSync][NozzleShortfall]")
{
    PrinterState s = h2d_other_left();
    s.nozzles[1].volume = nvtHighFlow;
    CHECK(project_nozzle_stats_strings(s, 2, SIZE_02) == std::vector<std::string>{ "High Flow#1", "Standard#1" });
    // The left extruder's nozzle not reported: one Standard, as the slice counts it.
    s.nozzles.pop_back();
    CHECK(project_nozzle_stats_strings(s, 2, SIZE_02) == std::vector<std::string>{ "Standard#1", "Standard#1" });
    // Matching nozzles and a rack: as reported.
    CHECK(project_nozzle_stats_strings(h2c_state(), 2, { 0.4, 0.4 }) == extruder_nozzle_stats_strings(h2c_state(), 2, { 0.4, 0.4 }));
    CHECK(project_nozzle_stats_strings(h2c_state(), 2, SIZE_02) == std::vector<std::string>{ "Standard#1", "" });
}

TEST_CASE("Pre-fill matches trays by colour and flags an all-on-one-side result", "[DualNozzleSync]")
{
    const PrinterState s    = h2c_state();
    const auto         used = plate4_used();
    const Arrangement  arr  = propose_arrangement(s, used, 10, std::vector<int>(10, 2));

    // F4 (yellow) and F8 (dark blue) find their spools in the right-side AMS.
    CHECK(arr.trays.at(3) == TrayRef{ 0, 3 });
    CHECK(arr.trays.at(7) == TrayRef{ 0, 1 });
    // F10 (#5D989E, grey teal) is closer to the right AMS's grey (#9B9EA0) than to its own dark
    // green spool (#057748) in the left AMS HT: colour matching alone puts all three on the right,
    // which is what went wrong on the owner's printer. The dialog shows a hint for this.
    CHECK(arr.trays.at(9) == TrayRef{ 1, 1 });
    CHECK(arr.filament_map[9] == 2);
    CHECK(all_on_one_side_with_trays_on_both(arr, s, used));
    // Unused filaments keep the prior map.
    CHECK(arr.filament_map[0] == 2);

    // A spool whose colour is close enough goes to the extruder that feeds it.
    PrinterState closer = s;
    closer.ams[0].trays[0].color = "5A969CFF"; // the AMS HT's spool
    const Arrangement arr2 = propose_arrangement(closer, used, 10, std::vector<int>(10, 2));
    CHECK(arr2.trays.at(9) == TrayRef{ 128, 0 });
    CHECK(arr2.filament_map == std::vector<int>{ 2, 2, 2, 2, 2, 2, 2, 2, 2, 1 });
    CHECK_FALSE(all_on_one_side_with_trays_on_both(arr2, closer, used));

    // A different filament type is avoided while a same-type spool exists.
    PrinterState typed = s;
    typed.ams[1].trays[3].type = "PETG";     // AMS 0 slot 4, the yellow spool
    typed.ams[2].trays[2].color = "F0D050FF"; // AMS 1 slot 3, a yellow PLA
    const Arrangement arr3 = propose_arrangement(typed, used, 10, {});
    CHECK(arr3.trays.at(3) == TrayRef{ 1, 2 });

    // Offline: the prior map is returned untouched, no trays.
    PrinterState off;
    std::vector<int> prior(10, 2);
    prior[9] = 1;
    const Arrangement arr4 = propose_arrangement(off, used, 10, prior);
    CHECK(arr4.filament_map == prior);
    CHECK(arr4.trays.empty());
}

TEST_CASE("The pre-fill keeps a filament off the extruder that does not reach its parts", "[DualNozzleSync]")
{
    const PrinterState     s    = h2c_state();
    const auto             used = plate4_used();
    const std::vector<int> right(10, 2);
    using KeepOff = std::vector<std::set<int>>; // left, right

    // F8 cannot be on the right, where its closest spool is: the left extruder's spool takes it.
    const Arrangement arr = propose_arrangement(s, used, 10, right, KeepOff{ {}, { 7 } });
    CHECK(arr.filament_map == std::vector<int>{ 2, 2, 2, 2, 2, 2, 2, 1, 2, 2 });
    CHECK(arr.trays.at(7) == TrayRef{ 128, 0 });
    CHECK(arr.trays.at(3) == TrayRef{ 0, 3 });
    CHECK(arr.trays.at(9) == TrayRef{ 1, 1 });

    // No spool on the side it has to be on: that side without a slot.
    PrinterState right_only = s;
    right_only.ams.erase(right_only.ams.begin());
    const Arrangement none = propose_arrangement(right_only, used, 10, right, KeepOff{ {}, { 7 } });
    CHECK(none.filament_map[7] == 1);
    CHECK(none.trays.count(7) == 0);

    // No printer: the prior map with that filament moved.
    const Arrangement offline = propose_arrangement(PrinterState(), used, 10, right, KeepOff{ {}, { 7 } });
    CHECK(offline.filament_map == std::vector<int>{ 2, 2, 2, 2, 2, 2, 2, 1, 2, 2 });

    // Kept off both sides, or nothing to keep off: as without the list.
    const Arrangement plain = propose_arrangement(s, used, 10, right);
    for (const KeepOff &keep_off : { KeepOff{ { 7 }, { 7 } }, KeepOff{ {}, {} }, KeepOff{ { 7 }, {} } }) {
        const Arrangement same = propose_arrangement(s, used, 10, right, keep_off);
        CHECK(same.filament_map == plain.filament_map);
        CHECK(same.trays == plain.trays);
    }
}

TEST_CASE("A confirmed tray is used only on its printer and for its filament type", "[DualNozzleSync]")
{
    Confirmation c;
    c.dev_id = "printer-a";
    c.trays  = { { 0, { 0, 3 } } };
    CHECK(confirmed_tray_fits(c, "printer-a", "PLA", "PLA"));
    CHECK_FALSE(confirmed_tray_fits(c, "printer-b", "PLA", "PLA"));
    CHECK_FALSE(confirmed_tray_fits(c, "printer-a", "PLA", "PETG"));
    CHECK_FALSE(confirmed_tray_fits(c, "printer-a", "PLA", ""));
    // Confirmed with no printer at hand: no tray of any printer was seen then.
    c.dev_id.clear();
    CHECK_FALSE(confirmed_tray_fits(c, "printer-a", "PLA", "PLA"));
}

TEST_CASE("Confirmation is remembered until something relevant changes", "[DualNozzleSync]")
{
    const PrinterState s    = h2c_state();
    const auto         used = plate4_used();
    std::vector<int>   map(10, 2);
    map[9] = 1;

    Confirmation c;
    CHECK(needs_confirmation(c, s, used, map) == ConfirmReason::NeverConfirmed);

    c.dev_id       = s.dev_id;
    c.state_fp     = state_fingerprint(s);
    c.filaments_fp = filaments_fingerprint(used);
    c.filament_map = map;
    c.trays        = { { 3, { 0, 3 } }, { 7, { 0, 1 } }, { 9, { 128, 0 } } };
    c.synced       = true;
    CHECK(needs_confirmation(c, s, used, map) == ConfirmReason::None);

    // Round trip through the project file.
    const Confirmation back = Confirmation::deserialize(c.serialize());
    CHECK(back.dev_id == c.dev_id);
    CHECK(back.state_fp == c.state_fp);
    CHECK(back.filament_map == c.filament_map);
    CHECK(back.trays.at(9) == TrayRef{ 128, 0 });
    CHECK(back.synced);
    CHECK(needs_confirmation(back, s, used, map) == ConfirmReason::None);
    CHECK(Confirmation::deserialize("garbage").empty());

    // Offline later: no nag.
    PrinterState off;
    CHECK(needs_confirmation(c, off, used, map) == ConfirmReason::None);

    PrinterState other = s;
    other.dev_id = "0948AD000000001";
    CHECK(needs_confirmation(c, other, used, map) == ConfirmReason::PrinterChanged);

    PrinterState swapped = s;
    swapped.ams[1].trays[3].color = "00FF00FF";
    CHECK(needs_confirmation(c, swapped, used, map) == ConfirmReason::PrinterStateChanged);

    auto recoloured = used;
    recoloured[0].color = "#FF0000";
    CHECK(needs_confirmation(c, s, recoloured, map) == ConfirmReason::FilamentsChanged);

    auto map2 = map;
    map2[3]   = 1;
    CHECK(needs_confirmation(c, s, used, map2) == ConfirmReason::MapChanged);
    CHECK(needs_confirmation(c, s, used, {}) == ConfirmReason::MapChanged);

    // Confirmed while offline, printer online now.
    Confirmation offline = c;
    offline.dev_id.clear();
    offline.state_fp.clear();
    offline.synced = false;
    CHECK(needs_confirmation(offline, off, used, map) == ConfirmReason::None);
    CHECK(needs_confirmation(offline, s, used, map) == ConfirmReason::NowSynced);
}

TEST_CASE("Slice gate: an unconfirmed plate never slices silently", "[DualNozzleSync]")
{
    const auto       used = plate4_used();
    std::vector<int> map(10, 2);
    map[9] = 1;

    // The owner's first H2D slice (2026-09-23): printer not connected / not synced yet, plate
    // never confirmed. No live data must not mean "slice with Auto For Flush".
    const PrinterState offline;
    const ConfirmReason fresh = needs_confirmation(Confirmation(), offline, used, {});
    CHECK(fresh == ConfirmReason::NeverConfirmed);
    CHECK(slice_gate(fresh, SliceTrigger::User) == SliceGate::ShowDialog);
    // Automatic re-slice after an edit: held back until the user confirms, not auto grouped.
    CHECK(slice_gate(fresh, SliceTrigger::Background) == SliceGate::Defer);
    // Phone / hub / hidden instance: nobody can answer, slice with the stored or automatic grouping.
    CHECK(slice_gate(fresh, SliceTrigger::Remote) == SliceGate::Proceed);

    // Same with the printer connected: still asked about.
    const ConfirmReason fresh_online = needs_confirmation(Confirmation(), h2c_state(), used, {});
    CHECK(slice_gate(fresh_online, SliceTrigger::User) == SliceGate::ShowDialog);
    CHECK(slice_gate(fresh_online, SliceTrigger::Background) == SliceGate::Defer);

    // Confirmed without printer data (the dialog's "not synced" Confirm & Slice): later slices,
    // user or automatic, go ahead while the printer stays offline.
    Confirmation c;
    c.filaments_fp = filaments_fingerprint(used);
    c.filament_map = map;
    c.synced       = false;
    const ConfirmReason confirmed = needs_confirmation(c, offline, used, map);
    CHECK(confirmed == ConfirmReason::None);
    for (SliceTrigger t : { SliceTrigger::User, SliceTrigger::Background, SliceTrigger::Remote })
        CHECK(slice_gate(confirmed, t) == SliceGate::Proceed);

    // The printer reports later: the user is asked again, an automatic slice waits.
    const ConfirmReason now_synced = needs_confirmation(c, h2c_state(), used, map);
    CHECK(now_synced == ConfirmReason::NowSynced);
    CHECK(slice_gate(now_synced, SliceTrigger::User) == SliceGate::ShowDialog);
    CHECK(slice_gate(now_synced, SliceTrigger::Background) == SliceGate::Defer);
    CHECK(slice_gate(now_synced, SliceTrigger::Remote) == SliceGate::Proceed);

    // Every other reason to re-confirm behaves the same way.
    for (ConfirmReason r : { ConfirmReason::PrinterChanged, ConfirmReason::PrinterStateChanged, ConfirmReason::FilamentsChanged,
                             ConfirmReason::MapChanged, ConfirmReason::UserRequested }) {
        CHECK(slice_gate(r, SliceTrigger::User) == SliceGate::ShowDialog);
        CHECK(slice_gate(r, SliceTrigger::Background) == SliceGate::Defer);
        CHECK(slice_gate(r, SliceTrigger::Remote) == SliceGate::Proceed);
    }
}

TEST_CASE("A printer change invalidates dual-nozzle slices", "[DualNozzleSync]")
{
    const PrinterState s  = h2c_state();
    const std::string  fp = state_fingerprint(s);
    CHECK_FALSE(slice_invalidated_by(s.dev_id, fp, s));
    // Going offline does not.
    CHECK_FALSE(slice_invalidated_by(s.dev_id, fp, PrinterState()));
    // Another printer selected in the Device tab does.
    CHECK(slice_invalidated_by(s.dev_id, fp, h2d_state()));
    // A spool change on the same printer does.
    PrinterState changed = s;
    changed.ams[2].trays.pop_back();
    CHECK(slice_invalidated_by(s.dev_id, fp, changed));
    // A slice made without printer data is invalidated once a printer reports.
    CHECK(slice_invalidated_by("", "", s));
}

TEST_CASE("Nozzle mapping request lists the rack and matches Bambu Studio's shape", "[DualNozzleSync][NozzleMapping]")
{
    using namespace Slic3r::BambuNozzleMapping;
    const PrinterState s = h2c_state();

    RequestInput in;
    in.calibration              = 1;
    in.extrude_cali_manual_mode = 1;
    in.filament_change_sequence = { 9, 3, 7, 3 }; // 0-based ids in print order
    in.mapped = { { 3, "0", "3", 3, "PMPL07", "#F7D959FF" }, { 7, "0", "1", 1, "PMPL07", "#042F56FF" }, { 9, "128", "0", 512, "PMPL07", "#5D989EFF" } };
    // The manual grouping: F10 on the left nozzle, F4/F8 on the right rack.
    in.filament_nozzles = { { 3, 1, 1, "0.4", nvtStandard }, { 7, 1, 2, "0.4", nvtStandard }, { 9, 0, 0, "0.4", nvtStandard } };
    in.printer_nozzles       = s.nozzles;
    in.physical_extruder_map = H2_MAP;
    in.preset_diameters      = { 0.4, 0.4 };

    const auto j = nlohmann::json::parse(build_v0_request(in))["print"];
    CHECK(j["command"] == "get_auto_nozzle_mapping");
    // filament_seq is an array indexed by 1-based filament id (Bambu builds it by integer index
    // on a null json); the fork used to send an object keyed by strings.
    REQUIRE(j["filament_seq"].is_array());
    CHECK(j["filament_seq"] == nlohmann::json({ -1, -1, -1, -1, 1, -1, -1, -1, 2, -1, 0 }));
    CHECK(j["ams_mapping"].size() == 33);
    CHECK(j["ams_mapping"][4] == 3);
    CHECK(j["ams_mapping"][8] == 1);
    CHECK(j["ams_mapping"][10] == (128 << 8));
    CHECK(j["ams_mapping"][1] == 0xFFFF);

    REQUIRE(j["fila_info"].size() == 3);
    CHECK(j["fila_info"][2]["id"] == 10);
    CHECK(j["fila_info"][2]["direction"] == 1);
    CHECK(j["fila_info"][2]["nozzle_d"] == "0.40");
    CHECK(j["fila_info"][0]["direction"] == 2);
    CHECK(j["fila_info"][0]["cate"] == "PMPL07");

    // nozzle_info: extruder nozzles (pos 0 = right/main, 1 = left) then the five rack nozzles
    // at 0x10 + n; the request the H2C refused on 2026-09-23 listed only the two extruders.
    const auto &noz = j["nozzle_info"];
    REQUIRE(noz.size() == 7);
    CHECK(noz[0]["pos"] == 0);
    CHECK(noz[1]["pos"] == 1);
    CHECK(noz[2]["pos"] == 0x10);
    CHECK(noz[6]["pos"] == 0x14);
    CHECK(noz[2]["nozzle_d"] == "0.40");
    CHECK(noz[2]["nozzle_v"] == "Standard");
    CHECK(noz[2].contains("wear"));
    CHECK(noz[2].contains("cate"));
    CHECK(noz[2].contains("color"));

    // An abnormal rack nozzle is left out, as Bambu's IsNormal() filter does.
    in.printer_nozzles[3].normal = false;
    CHECK(nlohmann::json::parse(build_v0_request(in))["print"]["nozzle_info"].size() == 6);

    // No nozzle report: the preset's two nozzles as before (left first, pos = physical id).
    in.printer_nozzles.clear();
    const auto fb = nlohmann::json::parse(build_v0_request(in))["print"]["nozzle_info"];
    REQUIRE(fb.size() == 2);
    CHECK(fb[0]["pos"] == 1);
    CHECK(fb[1]["pos"] == 0);
}

TEST_CASE("A refused or unanswered nozzle mapping never blocks Send", "[DualNozzleSync][NozzleMapping]")
{
    using namespace Slic3r::BambuNozzleMapping;
    // The H2D answered result=fail errno=1 to every query on 2026-09-23 (one black PLA on its own
    // extruder); jobs sent without nozzle_mapping print fine, so a refusal is a warning only.
    CHECK(reply_is_refusal("fail"));
    CHECK(reply_is_refusal("failed"));
    CHECK(reply_is_refusal("FAIL"));
    CHECK_FALSE(reply_is_refusal("success"));
    CHECK_FALSE(reply_is_refusal(""));

    for (QueryState s : { QueryState::None, QueryState::Waiting, QueryState::Accepted, QueryState::Refused, QueryState::NoAnswer })
        CHECK(send_gate(s).send_enabled);

    CHECK(send_gate(QueryState::Refused).warn);
    CHECK_FALSE(send_gate(QueryState::Refused).note);
    CHECK(send_gate(QueryState::Waiting).note);
    CHECK_FALSE(send_gate(QueryState::Waiting).warn);
    CHECK_FALSE(send_gate(QueryState::NoAnswer).warn);
    CHECK_FALSE(send_gate(QueryState::Accepted).warn);
    CHECK_FALSE(send_gate(QueryState::None).warn);
}

TEST_CASE("Nozzle mapping request for the refused one-filament H2D job", "[DualNozzleSync][NozzleMapping]")
{
    using namespace Slic3r::BambuNozzleMapping;
    // tests/h2d_sendrefuse.gcode.3mf: filament 2 (0-based 1), black PLA GFL01, sliced for the right
    // extruder, AMS A2 (ams 0 slot 1); H2D reports two 0.4 Standard extruder nozzles.
    RequestInput in;
    in.calibration              = 1;
    in.extrude_cali_manual_mode = 1;
    in.filament_change_sequence = { 1 };
    in.mapped                   = { { 1, "0", "1", 1, "GFL01", "161616FF" } };
    in.filament_nozzles         = { { 1, 1, 1, "0.4", nvtStandard } };
    DualNozzleSync::PrinterNozzle right, left;
    right.pos = 0; right.diameter = "0.4"; right.normal = true; right.color = "00000000";
    left.pos  = 1; left.diameter  = "0.4"; left.normal  = true; left.color  = "00000000";
    in.printer_nozzles       = { left, right };
    in.physical_extruder_map = { 1, 0 };
    in.preset_diameters      = { 0.4, 0.4 };

    // Golden: the request the send dialog logged for this plate (seq 20031, 2026-09-23 19:42),
    // which has BambuStudio's V0 shape. The H2D refused it; BambuStudio never sends it to an H2D
    // (no nozzle rack), see query_applies.
    const auto golden = nlohmann::json::parse(R"({"print":{"ams_mapping":[65535,65535,1,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535,65535],"calibration":1,"command":"get_auto_nozzle_mapping","extrude_cali_manual_mode":1,"fila_info":[{"cate":"GFL01","color":"161616FF","direction":2,"group":1,"id":2,"nozzle_d":"0.40","nozzle_v":"Standard"}],"filament_seq":[-1,-1,0],"nozzle_info":[{"cate":"","color":"00000000","nozzle_d":"0.40","nozzle_v":"Standard","pos":0,"wear":0.0},{"cate":"","color":"00000000","nozzle_d":"0.40","nozzle_v":"Standard","pos":1,"wear":0.0}],"sequence_id":"0"}})");
    const auto j = nlohmann::json::parse(build_v0_request(in));
    CHECK(j == golden);
}

TEST_CASE("Only printers with a nozzle rack are asked for a nozzle mapping", "[DualNozzleSync][NozzleMapping]")
{
    using namespace Slic3r::BambuNozzleMapping;
    // BambuStudio gates CheckErrorSyncNozzleMappingResultV0/V1 on DevNozzleRack::IsSupported()
    // (fun bit 60): the H2C is asked, the H2D never is (it answers result=fail errno=1).
    QueryConditions h2c;
    h2c.sliced_send        = true;
    h2c.dual_nozzle_preset = true;
    h2c.printer_has_rack   = true;
    h2c.right_nozzle_used  = true;
    h2c.has_ams_mapping    = true;
    CHECK(query_applies(h2c));

    QueryConditions h2d = h2c;
    h2d.printer_has_rack = false;
    CHECK_FALSE(query_applies(h2d));

    QueryConditions left_only = h2c;
    left_only.right_nozzle_used = false;
    CHECK_FALSE(query_applies(left_only));

    QueryConditions reprint = h2c;
    reprint.sliced_send = false;
    CHECK_FALSE(query_applies(reprint));

    QueryConditions no_ams = h2c;
    no_ams.has_ams_mapping = false;
    CHECK_FALSE(query_applies(no_ams));

    QueryConditions single = h2c;
    single.dual_nozzle_preset = false;
    CHECK_FALSE(query_applies(single));
}

// ---------------------------------------------------------------------------------------------
// External spools on a two-extruder printer (2026-10-09, an X2D user's report): one extruder fed
// from an AMS, the other from its own external spool holder. Made-up report in the shape the
// printer pushes (print.ams[].info carries the AMS's extruder, print.vir_slot[] the two holders,
// id "255" = main/right, "254" = deputy/left); no real serials.
// ---------------------------------------------------------------------------------------------

namespace {

// An X2D (model code N6): a one-slot AMS HT on the left extruder (physical 1) with beige PLA,
// nothing on the right extruder but a red PLA spool on the right external holder (vir_slot 255),
// and an empty left holder (vir_slot 254 reported without a spool, so no tray).
PrinterState x2d_ext_state()
{
    PrinterState s;
    s.dev_id                = "X2DTEST0000001";
    s.printer_type          = "N6";
    s.has_report            = true;
    s.physical_extruder_map = H2_MAP;
    s.ams.push_back({ 128, 1, 1, { tray(128, 0, "CBC6B8FF") } });
    s.ams.push_back({ 255, 0, 1, { tray(255, 0, "C12E1FFF") } });
    s.ams.push_back({ 254, 1, 1, {} });
    s.nozzles = { nozzle(0), nozzle(1) };
    return s;
}

std::vector<ProjectFilament> x2d_used()
{
    return { { 0, "#CBC6B8", "PLA", "GFA00" }, { 1, "#C12E1F", "PLA", "GFA00" } };
}

} // namespace

TEST_CASE("An extruder's external spool is a tray of that extruder", "[DualNozzleSync][ExternalSpool]")
{
    const PrinterState s = x2d_ext_state();

    // Not an AMS: extruder_ams_count stays what the printer's AMS units make it (the X2D user's log
    // showed exactly ["1#1|4#0", "1#0|4#0"]).
    CHECK(extruder_ams_count_strings(s, 2) == std::vector<std::string>{ "1#1|4#0", "1#0|4#0" });

    const std::vector<Tray> left  = trays_for_extruder(s, 0);
    const std::vector<Tray> right = trays_for_extruder(s, 1);
    REQUIRE(left.size() == 1);
    CHECK(left[0].ams_id == 128); // the empty left holder offers nothing
    REQUIRE(right.size() == 1);
    CHECK(right[0].ams_id == 255);
    CHECK(right[0].slot_id == 0);

    CHECK(s.has_loaded_ams_tray(0));
    CHECK_FALSE(s.has_loaded_ams_tray(1));

    // AMS trays are listed before an extruder's external spool.
    PrinterState h2d = h2d_state();
    h2d.ams.insert(h2d.ams.begin(), AmsUnit{ 255, 0, 1, { tray(255, 0, "00FF00FF") } });
    const std::vector<Tray> h2d_right = trays_for_extruder(h2d, 1);
    REQUIRE(h2d_right.size() == 3);
    CHECK(h2d_right[0].ams_id == 0);
    CHECK(h2d_right[2].ams_id == 255);
}

TEST_CASE("The pre-fill uses an extruder's external spool when it has no AMS", "[DualNozzleSync][ExternalSpool]")
{
    const PrinterState s = x2d_ext_state();

    // Both filaments start on the left (the user's first slice: filament_map 1 1).
    const Arrangement arr = propose_arrangement(s, x2d_used(), 5, { 1, 1, 1, 1, 1 });
    CHECK(arr.filament_map == std::vector<int>{ 1, 2, 1, 1, 1 });
    REQUIRE(arr.trays.count(0));
    CHECK(arr.trays.at(0) == TrayRef{ 128, 0 });
    REQUIRE(arr.trays.count(1));
    CHECK(arr.trays.at(1) == TrayRef{ 255, 0 });
    CHECK(validate_arrangement(arr, s, x2d_used(), 2).empty());
    // Spools on both sides, so the one-side hint has something to say.
    Arrangement one_side = arr;
    one_side.filament_map[1] = 1;
    CHECK(all_on_one_side_with_trays_on_both(one_side, s, x2d_used()));

    // An extruder that has an AMS does not get its external spool automatically, however close the
    // colour (BambuStudio maps an external spool only for an extruder without an AMS) - but it is
    // still offered for a manual pick.
    PrinterState h2d = h2d_state();
    h2d.ams.push_back({ 255, 0, 1, { tray(255, 0, "00FF00FF") } });
    const std::vector<ProjectFilament> green{ { 0, "#00FF00", "PLA", "GFA00" } };
    const Arrangement h2d_arr = propose_arrangement(h2d, green, 1, { 2 });
    REQUIRE(h2d_arr.trays.count(0));
    CHECK_FALSE(BambuExtruderMap::is_external_spool_ams_id(h2d_arr.trays.at(0).ams_id));
    Arrangement manual = h2d_arr;
    manual.filament_map    = { 2 };
    manual.trays[0]        = TrayRef{ 255, 0 };
    CHECK(validate_arrangement(manual, h2d, green, 2).empty());
}

TEST_CASE("A filament may only take its own extruder's external spool", "[DualNozzleSync][ExternalSpool]")
{
    PrinterState s = x2d_ext_state();
    s.ams[2].trays.push_back(tray(254, 0, "000000FF")); // a spool on the left holder too

    Arrangement arr;
    arr.filament_map = { 1, 2 };
    arr.trays[0]     = TrayRef{ 128, 0 };
    arr.trays[1]     = TrayRef{ 254, 0 }; // filament 2 prints on the right, Ext-L feeds the left
    const auto issues = validate_arrangement(arr, s, x2d_used(), 2);
    REQUIRE(issues.size() == 1);
    CHECK(issues[0].kind == Issue::Kind::TrayOnOtherExtruder);
    CHECK(issues[0].filament == 1);

    arr.trays[1] = TrayRef{ 255, 0 };
    CHECK(validate_arrangement(arr, s, x2d_used(), 2).empty());

    // The spool taken off the right holder: the confirmed tray is missing.
    PrinterState unloaded = x2d_ext_state();
    unloaded.ams[1].trays.clear();
    const auto missing = validate_arrangement(arr, unloaded, x2d_used(), 2);
    REQUIRE(missing.size() == 1);
    CHECK(missing[0].kind == Issue::Kind::TrayMissing);
}

TEST_CASE("A loaded external spool is part of the printer state an arrangement was confirmed for", "[DualNozzleSync][ExternalSpool]")
{
    // An empty holder changes nothing: AMS-only printers keep the fingerprint they had.
    PrinterState plain = h2d_state();
    PrinterState empty_holders = h2d_state();
    empty_holders.ams.push_back({ 254, 1, 1, {} });
    empty_holders.ams.push_back({ 255, 0, 1, {} });
    CHECK(state_fingerprint(plain) == state_fingerprint(empty_holders));

    // A spool on a holder, or a different one, does change it.
    const PrinterState x2d = x2d_ext_state();
    PrinterState       other_colour = x2d_ext_state();
    other_colour.ams[1].trays[0].color = "0000FFFF";
    CHECK(state_fingerprint(x2d) != state_fingerprint(other_colour));
    PrinterState unloaded = x2d_ext_state();
    unloaded.ams[1].trays.clear();
    CHECK(state_fingerprint(x2d) != state_fingerprint(unloaded));

    // A confirmation naming the external spool survives the project file round trip.
    Confirmation c;
    c.dev_id       = x2d.dev_id;
    c.synced       = true;
    c.state_fp     = state_fingerprint(x2d);
    c.filaments_fp = filaments_fingerprint(x2d_used());
    c.filament_map = { 1, 2 };
    c.trays[0]     = TrayRef{ 128, 0 };
    c.trays[1]     = TrayRef{ 255, 0 };
    const Confirmation back = Confirmation::deserialize(c.serialize());
    REQUIRE(back.trays.count(1));
    CHECK(back.trays.at(1) == TrayRef{ 255, 0 });
    CHECK(needs_confirmation(back, x2d, x2d_used(), { 1, 2 }) == ConfirmReason::None);
    CHECK(needs_confirmation(back, other_colour, x2d_used(), { 1, 2 }) == ConfirmReason::PrinterStateChanged);
}
