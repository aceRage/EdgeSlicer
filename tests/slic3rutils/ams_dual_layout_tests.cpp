// The Device tab's filament area on two-extruder Bambu printers, and AMS remote drying.
//
// Covered with no printer, no window and no broker:
//   * how the "info" / "fun2" hex strings are read (Bambu's get_flag_bits_no_border),
//   * which side (extruder) each AMS unit and external spool lands on, and how the body pages are cut,
//   * the slot labels and the "loaded" test for an extruder's current slot,
//   * the drying presets, limits and checks of Bambu Studio's AMS Dryness Control, and
//   * the exact ams_filament_drying payloads, compared field for field with what Bambu Studio sends
//     (DevFilaSystem::CtrlAmsStartDryingHour / CtrlAmsStopDrying). Nothing here is ever sent.

#include <catch2/catch.hpp>

#include "slic3r/GUI/AmsDrying.hpp"
#include "slic3r/GUI/AmsDualLayout.hpp"
#include "slic3r/GUI/AmsTypes.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>
#include <vector>

using namespace Slic3r::GUI;
using nlohmann::json;

namespace {

std::vector<std::string> ids(const AmsDual::Side &side)
{
    std::vector<std::string> out;
    for (const AmsDual::UnitRef &u : side.units)
        out.push_back(u.ams_id);
    return out;
}

AmsDual::UnitRef unit(const std::string &id, int type, int extruder, int slots)
{
    AmsDual::UnitRef u;
    u.ams_id      = id;
    u.type        = type;
    u.extruder_id = extruder;
    u.slot_count  = slots;
    return u;
}

// One spool in the unit.
std::vector<AmsDrying::LoadedSlot> in_slot(const std::string &type) { return { { "HT-A", type } }; }

bool has_issue(const AmsDrying::Check &c, AmsDrying::Issue i) { return std::find(c.issues.begin(), c.issues.end(), i) != c.issues.end(); }

} // namespace

TEST_CASE("Flag bits are read from hex strings of any length", "[AmsDual]")
{
    using AmsDual::flag_bits_no_border;
    CHECK(flag_bits_no_border("0", 0, 4) == 0);
    CHECK(flag_bits_no_border("4", 0, 4) == 4);
    CHECK(flag_bits_no_border("124", 8, 4) == 1);
    CHECK(flag_bits_no_border("0x124", 8, 4) == 1);
    CHECK(flag_bits_no_border("  124 ", 4, 4) == 2);
    // Bits past the end read as 0, as do garbage and bad arguments.
    CHECK(flag_bits_no_border("F", 4, 4) == 0);
    CHECK(flag_bits_no_border("zz", 0, 4) == 0);
    CHECK(flag_bits_no_border("FF", -1, 4) == 0);
    CHECK(flag_bits_no_border("FF", 0, 0) == 0);
    // fun2 grows past 64 bits; bit 5 is still the fifth bit of the last digit, and a high bit is reachable.
    const std::string fun2 = "8000000000000000000020";
    CHECK(flag_bits_no_border(fun2, 5) == 1);
    CHECK(flag_bits_no_border(fun2, 87) == 1);
    CHECK(flag_bits_no_border(fun2, 86) == 0);
}

TEST_CASE("A unit's info field names its type, extruder and drying state", "[AmsDual]")
{
    // AMS HT (4) on the deputy extruder (1), drying (2), sub-status dehumidify (2), fan 1 on.
    // type | dry<<4 | extruder<<8 | fan1<<18 | sub<<22  =  0x4 | 0x20 | 0x100 | 0x40000 | 0x800000
    const AmsDual::UnitInfoBits b = AmsDual::parse_unit_info("840124");
    CHECK(b.type == AmsDual::UNIT_N3S);
    CHECK(b.dry_status == int(AmsDrying::DryStatus::Drying));
    CHECK(b.extruder_id == AmsDual::DEPUTY_EXTRUDER);
    CHECK(b.dry_fan1 == 1);
    CHECK(b.dry_fan2 == 0);
    CHECK(b.dry_sub_status == int(AmsDrying::DrySubStatus::Dehumidify));

    // A plain AMS on the main extruder, idle.
    const AmsDual::UnitInfoBits a = AmsDual::parse_unit_info("1");
    CHECK(a.type == AmsDual::UNIT_AMS);
    CHECK(a.extruder_id == AmsDual::MAIN_EXTRUDER);
    CHECK(a.dry_status == 0);

    CHECK(AmsDual::fun2_supports_remote_dry("20"));
    CHECK(AmsDual::fun2_supports_remote_dry("0x3f"));
    CHECK_FALSE(AmsDual::fun2_supports_remote_dry("1f"));
    CHECK_FALSE(AmsDual::fun2_supports_remote_dry(""));
}

TEST_CASE("Two-extruder printers put the deputy extruder's units on the left", "[AmsDual]")
{
    // The owner's H2D: an AMS HT and the left spool on the left extruder, a 4-slot AMS and the right spool
    // on the right one. The order the printer lists them in does not matter.
    const std::vector<AmsDual::UnitRef> units = {
        unit("255", AmsDual::UNIT_EXT_SPOOL, 0, 1),
        unit("0", AmsDual::UNIT_N3F, AmsDual::MAIN_EXTRUDER, 4),
        unit("254", AmsDual::UNIT_EXT_SPOOL, 0, 1),
        unit("128", AmsDual::UNIT_N3S, AmsDual::DEPUTY_EXTRUDER, 1),
    };
    const auto sides = AmsDual::group_units(units, 2);
    REQUIRE(sides.size() == 2);

    CHECK(sides[0].extruder_id == AmsDual::DEPUTY_EXTRUDER);
    CHECK(ids(sides[0]) == std::vector<std::string>{"128", "254"});
    // Two single-slot units share one page, as Bambu shows "A" and "Ext" side by side.
    CHECK(sides[0].pages == std::vector<std::vector<int>>{{0, 1}});

    CHECK(sides[1].extruder_id == AmsDual::MAIN_EXTRUDER);
    CHECK(ids(sides[1]) == std::vector<std::string>{"0", "255"});
    CHECK(sides[1].pages == std::vector<std::vector<int>>{{0}, {1}});

    CHECK(AmsDual::side_of_unit(sides, "128") == 0);
    CHECK(AmsDual::side_of_unit(sides, "255") == 1);
    CHECK(AmsDual::side_of_unit(sides, "7") == -1);
    CHECK(AmsDual::page_of_unit(sides[1], "255") == 1);
    CHECK(AmsDual::page_of_unit(sides[1], "128") == -1);
}

TEST_CASE("Pages: a multi-slot unit alone, single-slot units two at a time", "[AmsDual]")
{
    const std::vector<AmsDual::UnitRef> units = {
        unit("129", AmsDual::UNIT_N3S, AmsDual::MAIN_EXTRUDER, 1), unit("1", AmsDual::UNIT_AMS, AmsDual::MAIN_EXTRUDER, 4),
        unit("128", AmsDual::UNIT_N3S, AmsDual::MAIN_EXTRUDER, 1), unit("0", AmsDual::UNIT_AMS, AmsDual::MAIN_EXTRUDER, 4),
        unit("130", AmsDual::UNIT_N3S, AmsDual::MAIN_EXTRUDER, 1), unit("255", AmsDual::UNIT_EXT_SPOOL, 0, 1),
    };
    const auto sides = AmsDual::group_units(units, 2);
    REQUIRE(sides.size() == 2);
    CHECK(sides[0].units.empty());
    CHECK(sides[0].pages.empty());
    // Numeric id order, spool last.
    CHECK(ids(sides[1]) == std::vector<std::string>{"0", "1", "128", "129", "130", "255"});
    CHECK(sides[1].pages == std::vector<std::vector<int>>{{0}, {1}, {2, 3}, {4, 5}});
}

TEST_CASE("One extruder: everything on one side, the spool included", "[AmsDual]")
{
    const std::vector<AmsDual::UnitRef> units = {
        unit("254", AmsDual::UNIT_EXT_SPOOL, 0, 1),
        unit("1", AmsDual::UNIT_AMS, AmsDual::MAIN_EXTRUDER, 4),
        unit("0", AmsDual::UNIT_AMS, AmsDual::MAIN_EXTRUDER, 4),
    };
    const auto sides = AmsDual::group_units(units, 1);
    REQUIRE(sides.size() == 1);
    CHECK(sides[0].extruder_id == AmsDual::MAIN_EXTRUDER);
    CHECK(ids(sides[0]) == std::vector<std::string>{"0", "1", "254"});
    CHECK(AmsDual::extruder_of_virtual_slot(254, 1) == AmsDual::MAIN_EXTRUDER);
    CHECK(AmsDual::extruder_of_virtual_slot(254, 2) == AmsDual::DEPUTY_EXTRUDER);
    CHECK(AmsDual::extruder_of_virtual_slot(255, 2) == AmsDual::MAIN_EXTRUDER);
}

TEST_CASE("A unit naming an extruder the printer does not have shows with the main one", "[AmsDual]")
{
    const auto sides = AmsDual::group_units({unit("2", AmsDual::UNIT_AMS, 5, 4), unit("3", AmsDual::UNIT_AMS, AmsDual::DEPUTY_EXTRUDER, 4)}, 2);
    CHECK(ids(sides[0]) == std::vector<std::string>{"3"});
    CHECK(ids(sides[1]) == std::vector<std::string>{"2"});
}

TEST_CASE("Slot labels follow Bambu's naming", "[AmsDual]")
{
    CHECK(AmsDual::slot_label(unit("0", AmsDual::UNIT_AMS, 0, 4), 0) == "A1");
    CHECK(AmsDual::slot_label(unit("0", AmsDual::UNIT_AMS, 0, 4), 2) == "A3");
    CHECK(AmsDual::slot_label(unit("3", AmsDual::UNIT_N3F, 0, 4), 3) == "D4");
    CHECK(AmsDual::slot_label(unit("128", AmsDual::UNIT_N3S, 0, 1), 0) == "A");
    CHECK(AmsDual::slot_label(unit("129", AmsDual::UNIT_N3S, 0, 1), 0) == "B");
    CHECK(AmsDual::slot_label(unit("254", AmsDual::UNIT_EXT_SPOOL, 0, 1), 0) == "Ext");
    CHECK(AmsDual::slot_label(unit("255", AmsDual::UNIT_AMS, 0, 4), 0) == "Ext");
    CHECK(AmsDual::slot_label(unit("x", AmsDual::UNIT_AMS, 0, 4), 0) == "?");
}

TEST_CASE("An extruder is loaded unless its current slot is 255", "[AmsDual]")
{
    CHECK_FALSE(AmsDual::slot_is_loaded("255", "255"));
    CHECK_FALSE(AmsDual::slot_is_loaded("", ""));
    CHECK(AmsDual::slot_is_loaded("0", "2"));
    CHECK(AmsDual::slot_is_loaded("128", "0"));
    CHECK(AmsDual::slot_is_loaded("254", "0"));
    CHECK(AmsDual::slot_is_loaded("255", "0"));
}

TEST_CASE("Only heated units with firmware support get the dryness dialog", "[AmsDrying]")
{
    using namespace AmsDrying;
    CHECK(unit_has_heater(AmsDual::UNIT_N3F));
    CHECK(unit_has_heater(AmsDual::UNIT_N3S));
    CHECK_FALSE(unit_has_heater(AmsDual::UNIT_AMS));
    CHECK_FALSE(unit_has_heater(AmsDual::UNIT_AMS_LITE));
    CHECK_FALSE(unit_has_heater(AmsDual::UNIT_EXT_SPOOL));

    CHECK(unit_supports_remote_dry(true, AmsDual::UNIT_N3F));
    CHECK(unit_supports_remote_dry(true, AmsDual::UNIT_N3S));
    CHECK_FALSE(unit_supports_remote_dry(false, AmsDual::UNIT_N3F)); // fun2 bit 5 not set
    CHECK_FALSE(unit_supports_remote_dry(true, AmsDual::UNIT_AMS));
}

TEST_CASE("Drying state is read from the unit's report and kept across partial pushes", "[AmsDrying]")
{
    using namespace AmsDrying;
    DryState st;
    CHECK(is_idle(st)); // nothing reported yet

    parse_dry_fields(json::parse(R"({"id":"128","info":"840124","dry_time":615,
        "dry_setting":{"dry_filament":"PLA","dry_temperature":45,"dry_duration":24},
        "dry_sf_reason":[6]})"),
                     st);
    CHECK(st.has_status);
    CHECK(st.status == int(DryStatus::Drying));
    CHECK(st.sub_status == int(DrySubStatus::Dehumidify));
    CHECK(st.fan1 == 1);
    CHECK(st.has_settings);
    CHECK(st.setting_filament == "PLA");
    CHECK(st.setting_temp == 45);
    CHECK(st.setting_hours == 24);
    CHECK(st.has_cannot_reasons);
    CHECK(st.cannot_reasons == std::vector<int>{int(CannotDryReason::DryingInProgress)});
    CHECK_FALSE(is_idle(st));
    CHECK(is_drying_active(st.status));

    // An incremental push without those fields changes nothing.
    parse_dry_fields(json::parse(R"({"id":"128","humidity":"3"})"), st);
    CHECK(st.status == int(DryStatus::Drying));
    CHECK(st.setting_temp == 45);

    // Settings may arrive as strings.
    parse_dry_fields(json::parse(R"({"dry_setting":{"dry_filament":"ABS","dry_temperature":"80","dry_duration":"8"}})"), st);
    CHECK(st.setting_temp == 80);
    CHECK(st.setting_hours == 8);

    // Cooling counts as idle (Start is offered again), Error does not.
    DryState cooling;
    parse_dry_fields(json::parse(R"({"info":"34"})"), cooling);
    CHECK(cooling.status == int(DryStatus::Cooling));
    CHECK(is_idle(cooling));
    DryState err;
    parse_dry_fields(json::parse(R"({"info":"54"})"), err);
    CHECK(is_error(err));
    CHECK_FALSE(is_idle(err));
}

TEST_CASE("The drying sun follows the status, or the remaining time on older firmware", "[AmsDrying]")
{
    using namespace AmsDrying;
    DryState none;
    CHECK(shows_drying_icon(none, true, 30));   // no status reported: fall back to time left
    CHECK_FALSE(shows_drying_icon(none, true, 0));
    DryState drying;
    drying.has_status = true;
    drying.status     = int(DryStatus::Drying);
    CHECK(shows_drying_icon(drying, true, 0));
    CHECK_FALSE(shows_drying_icon(drying, false, 0)); // firmware without remote dry: status not trusted
    DryState cooling;
    cooling.has_status = true;
    cooling.status     = int(DryStatus::Cooling);
    CHECK_FALSE(shows_drying_icon(cooling, true, 30));
}

TEST_CASE("Hardware limits per heated unit", "[AmsDrying]")
{
    using namespace AmsDrying;
    Limits l;
    REQUIRE(limits_for(AmsDual::UNIT_N3F, l)); // AMS 2 Pro
    CHECK(l.min_temp == 45);
    CHECK(l.max_temp == 65);
    CHECK(l.min_hours == 1);
    CHECK(l.max_hours == 72);
    REQUIRE(limits_for(AmsDual::UNIT_N3S, l)); // AMS HT
    CHECK(l.min_temp == 45);
    CHECK(l.max_temp == 85);
    CHECK(l.min_hours == 1);
    CHECK(l.max_hours == 72);
    CHECK_FALSE(limits_for(AmsDual::UNIT_AMS, l));
    // A firmware that still caps at 24 h is respected; a higher report does not raise 72.
    REQUIRE(limits_for(AmsDual::UNIT_N3F, l, 24));
    CHECK(l.max_hours == 24);
    REQUIRE(limits_for(AmsDual::UNIT_N3S, l, 24));
    CHECK(l.max_hours == 24);
    REQUIRE(limits_for(AmsDual::UNIT_N3F, l, 100));
    CHECK(l.max_hours == 72);
}

TEST_CASE("Drying presets are Bambu's, keyed by filament type", "[AmsDrying]")
{
    using namespace AmsDrying;
    const Preset *pla = preset_for_type("PLA");
    REQUIRE(pla);
    CHECK(preset_temp(*pla, AmsDual::UNIT_N3F, false) == 45);
    CHECK(preset_hours(*pla, AmsDual::UNIT_N3S, false) == 12);
    CHECK(preset_fully_dries_on(*pla, AmsDual::UNIT_N3F));
    CHECK(preset_fully_dries_on(*pla, AmsDual::UNIT_N3S));

    const Preset *abs = preset_for_type("abs"); // case does not matter
    REQUIRE(abs);
    CHECK(preset_temp(*abs, AmsDual::UNIT_N3F, false) == 65);
    CHECK(preset_temp(*abs, AmsDual::UNIT_N3S, false) == 80);
    CHECK(preset_temp(*abs, AmsDual::UNIT_N3S, true) == 75);
    CHECK(preset_hours(*abs, AmsDual::UNIT_N3S, false) == 8);
    CHECK_FALSE(preset_fully_dries_on(*abs, AmsDual::UNIT_N3F)); // limitations ["1"]: AMS HT only
    CHECK(preset_fully_dries_on(*abs, AmsDual::UNIT_N3S));

    const Preset *tpu = preset_for_type("TPU");
    REQUIRE(tpu);
    CHECK(preset_hours(*tpu, AmsDual::UNIT_N3S, false) == 18);

    CHECK(preset_for_type("PLA-CF") != pla);        // its own entry
    CHECK(preset_for_type("PLA-S") == pla);         // family fallback
    CHECK(preset_for_type("Sup.PLA") == nullptr);
    CHECK(preset_for_type("") == nullptr);
    CHECK(cooling_temp_for("ABS") == 80);           // softening temperature
    CHECK(cooling_temp_for("PLA") == 50);
    CHECK(cooling_temp_for("MYSTERY") == 50);       // Bambu's default
    CHECK(&fallback_preset() == pla);

    const auto types = preset_types();
    CHECK(types.front() == "PLA");
    CHECK(std::find(types.begin(), types.end(), "PPA-CF") != types.end());
}

TEST_CASE("The recommended temperature is the lowest over what is loaded", "[AmsDrying]")
{
    using namespace AmsDrying;
    std::string def;
    CHECK(recommended_temp(AmsDual::UNIT_N3S, {"PETG", "ABS", "PLA"}, false, &def) == 45);
    CHECK(def == "PLA");
    CHECK(recommended_temp(AmsDual::UNIT_N3S, {"ABS"}, false, &def) == 80);
    CHECK(def == "ABS");
    // Printing: min(print temperature, softening, heat distortion) - ABS on AMS HT: min(75, 80, 90).
    CHECK(recommended_temp(AmsDual::UNIT_N3S, {"ABS"}, true, &def) == 75);
    // PETG on AMS 2 Pro while printing: min(55, 60, 75).
    CHECK(recommended_temp(AmsDual::UNIT_N3F, {"PETG"}, true) == 55);
    // Nothing loaded, an empty type or an unknown one: PLA.
    CHECK(recommended_temp(AmsDual::UNIT_N3F, {}, false, &def) == 45);
    CHECK(def == "PLA");
    CHECK(recommended_temp(AmsDual::UNIT_N3S, {"", "ABS"}, false, &def) == 45);
    CHECK(recommended_temp(AmsDual::UNIT_N3S, {"UNOBTAINIUM"}, false, &def) == 45);
}

TEST_CASE("Start is refused outside Bambu's limits", "[AmsDrying]")
{
    using namespace AmsDrying;
    const int N3F = AmsDual::UNIT_N3F, N3S = AmsDual::UNIT_N3S;

    // Within limits, nothing to say.
    Check c = check_request(N3F, "PLA", 45, 12, false, in_slot("PLA"));
    CHECK(c.can_start);
    CHECK(c.issues.empty());

    // Hardware range.
    c = check_request(N3F, "ABS", 70, 8, false, {});
    CHECK_FALSE(c.can_start);
    CHECK(has_issue(c, Issue::TempAboveMax));
    c = check_request(N3S, "ABS", 85, 8, false, {});
    CHECK(c.can_start);
    c = check_request(N3S, "ABS", 86, 8, false, {});
    CHECK(has_issue(c, Issue::TempAboveMax));
    c = check_request(N3S, "PLA", 44, 8, false, {});
    CHECK_FALSE(c.can_start);
    CHECK(has_issue(c, Issue::TempBelowMin));

    // A filament this unit cannot fully dry: a warning, not a refusal.
    c = check_request(N3F, "ABS", 65, 12, false, {});
    CHECK(c.can_start);
    CHECK(has_issue(c, Issue::MayNotFullyDry));
    c = check_request(N3F, "WHATEVER", 50, 12, false, {});
    CHECK(has_issue(c, Issue::MayNotFullyDry));

    // Hours: 1, 24, 36 and 72 start; 0 and 73 do not. Same range on AMS 2 Pro and AMS HT.
    for (int unit : { N3F, N3S }) {
        CAPTURE(unit);
        c = check_request(unit, "PLA", 45, 0, false, {});
        CHECK_FALSE(c.can_start);
        CHECK(has_issue(c, Issue::HoursBelowMin));
        c = check_request(unit, "PLA", 45, 73, false, {});
        CHECK_FALSE(c.can_start);
        CHECK(has_issue(c, Issue::HoursAboveMax));
        CHECK(check_request(unit, "PLA", 45, 1, false, {}).can_start);
        CHECK(check_request(unit, "PLA", 45, 24, false, {}).can_start);
        CHECK(check_request(unit, "PLA", 45, 36, false, {}).can_start);
        CHECK(check_request(unit, "PLA", 45, 72, false, {}).can_start);
        // Older firmware that still caps at 24 h: 36 h is refused, 24 h is not.
        CHECK_FALSE(check_request(unit, "PLA", 45, 36, false, {}, 24).can_start);
        CHECK(has_issue(check_request(unit, "PLA", 45, 36, false, {}, 24), Issue::HoursAboveMax));
        CHECK(check_request(unit, "PLA", 45, 24, false, {}, 24).can_start);
    }

    // Heat distortion only matters with filament inserted: PLA's is 45 degC.
    c = check_request(N3S, "PLA", 55, 12, false, in_slot("PLA"));
    CHECK_FALSE(c.can_start);
    CHECK(has_issue(c, Issue::AboveHeatDistortion));
    CHECK(c.heat_distortion == 45);
    CHECK(check_request(N3S, "PLA", 55, 12, false, {}).can_start);

    // While the unit feeds the print, the recommended temperature is the cap.
    c = check_request(N3S, "ABS", 80, 8, true, in_slot("ABS"));
    CHECK_FALSE(c.can_start);
    CHECK(has_issue(c, Issue::AbovePrintingLimit));
    CHECK(check_request(N3S, "ABS", 75, 8, true, in_slot("ABS")).can_start);
    // A longer timer does not lift that cap.
    c = check_request(N3S, "ABS", 80, 36, true, in_slot("ABS"));
    CHECK_FALSE(c.can_start);
    CHECK(has_issue(c, Issue::AbovePrintingLimit));
    CHECK(check_request(N3S, "ABS", 75, 36, true, in_slot("ABS")).can_start);
    CHECK(check_request(N3F, "PETG", 55, 72, true, in_slot("PETG")).can_start);
    CHECK_FALSE(check_request(N3F, "PETG", 65, 72, true, in_slot("PETG")).can_start);

    // No heater, no drying.
    CHECK_FALSE(check_request(AmsDual::UNIT_AMS, "PLA", 45, 12, false, {}).can_start);
}

TEST_CASE("No start command heats a loaded filament above what it stands", "[AmsDrying]")
{
    using namespace AmsDrying;
    const int N3F = AmsDual::UNIT_N3F, N3S = AmsDual::UNIT_N3S;
    // The temperature a start command would carry, 0 when there is none.
    auto sent = [](int unit, const std::string &picked, int temp, bool printing, const std::vector<LoadedSlot> &loaded) {
        const json j = start_command("1", 128, unit, picked, temp, 12, false, printing, loaded);
        return j.is_null() ? 0 : j["print"]["temp"].get<int>();
    };

    // PLA in the AMS HT and "PA-CF" picked in the list: 85 degC reached the PLA.
    CHECK(sent(N3S, "PA-CF", 85, false, in_slot("PLA")) == 0);
    CHECK(sent(N3S, "PA-CF", 46, false, in_slot("PLA")) == 0);
    CHECK(sent(N3S, "PA-CF", 45, false, in_slot("PLA")) == 45);
    Check c = check_request(N3S, "PA-CF", 85, 12, false, in_slot("PLA"));
    CHECK(has_issue(c, Issue::AboveLoadedFilament));
    CHECK(c.heat_distortion == 45);
    CHECK(c.limiting.slot == "HT-A");
    CHECK(c.limiting.type == "PLA");
    CHECK(c.limiting_known);

    // What stands the heat is dried as before, and so is an empty unit's.
    CHECK(sent(N3S, "PA-CF", 85, false, in_slot("PA-CF")) == 85);
    CHECK(sent(N3S, "PA-CF", 85, false, in_slot("ABS")) == 85);
    CHECK(sent(N3S, "PA-CF", 85, false, {}) == 85);

    // Four slots: the one that stands the least decides, wherever it is.
    const std::vector<LoadedSlot> mixed = { { "A1", "PETG" }, { "A2", "ABS" }, { "A3", "PLA" }, { "A4", "PETG" } };
    CHECK(sent(N3F, "PETG", 65, false, mixed) == 0);
    c = check_request(N3F, "PETG", 65, 12, false, mixed);
    CHECK(c.limiting.slot == "A3");
    CHECK(sent(N3F, "PETG", 65, false, { { "A1", "PETG" }, { "A2", "ABS" } }) == 65);
    CHECK(sent(N3S, "ABS", 80, false, in_slot("PETG")) == 0);
    CHECK(sent(N3S, "ABS", 75, false, in_slot("PETG")) == 75);
    CHECK(sent(N3S, "ABS", 75, false, in_slot("TPU")) == 0);

    // A spool nobody named, or of a type without a preset, may be PLA.
    for (const char *type : { "", "PVB", "UNOBTAINIUM" }) {
        CAPTURE(type);
        CHECK(sent(N3S, "PA-CF", 85, false, in_slot(type)) == 0);
        CHECK(sent(N3S, "PA-CF", 45, false, in_slot(type)) == 45);
        c = check_request(N3S, "PA-CF", 85, 12, false, in_slot(type));
        CHECK(has_issue(c, Issue::AboveLoadedFilament));
        CHECK_FALSE(c.limiting_known);
        CHECK(c.limiting.type == type);
    }

    // While the unit feeds the print, the lower limit for that holds, whatever is picked.
    CHECK(sent(N3S, "PA-CF", 85, true, in_slot("ABS")) == 0);
    CHECK(sent(N3S, "PA-CF", 75, true, in_slot("ABS")) == 75);
    CHECK(sent(N3S, "PA-CF", 85, true, in_slot("PLA")) == 0);

    // Nothing else a unit refuses gets a command either.
    CHECK(sent(N3F, "ABS", 70, false, {}) == 0);
    CHECK(sent(AmsDual::UNIT_AMS, "PLA", 45, false, {}) == 0);

    // The AMS counts as cooled down once the softest filament in it is safe, not the picked one.
    CHECK(start_command("1", 128, N3S, "PA-CF", 45, 12, false, false, in_slot("PLA"))["print"]["cooling_temp"] == 50);
    CHECK(start_command("1", 128, N3S, "PA-CF", 85, 12, false, false, in_slot("PA-CF"))["print"]["cooling_temp"] == 150);
    CHECK(start_command("1", 128, N3S, "PLA", 45, 12, false, false, in_slot("PA-CF"))["print"]["cooling_temp"] == 50);
}

TEST_CASE("Start and Stop send exactly what Bambu Studio sends", "[AmsDrying]")
{
    using namespace AmsDrying;
    // DevFilaSystem::CtrlAmsStartDryingHour(ams_id, filament_type, temp, hours, rotate_tray, cooling_temp, false).
    CHECK(build_start("42", 128, "PLA", 45, 12, true, 50) == json::parse(R"({"print":{
        "command":"ams_filament_drying","sequence_id":"42","ams_id":128,"mode":1,"filament":"PLA",
        "temp":45,"duration":12,"humidity":0,"rotate_tray":true,"cooling_temp":50,"close_power_conflict":false}})"));

    CHECK(build_start("7", 0, "ABS", 65, 8, false, cooling_temp_for("ABS")) == json::parse(R"({"print":{
        "command":"ams_filament_drying","sequence_id":"7","ams_id":0,"mode":1,"filament":"ABS",
        "temp":65,"duration":8,"humidity":0,"rotate_tray":false,"cooling_temp":80,"close_power_conflict":false}})"));

    // DevFilaSystem::CtrlAmsStopDrying(ams_id).
    CHECK(build_stop("43", 129) == json::parse(R"({"print":{
        "command":"ams_filament_drying","sequence_id":"43","ams_id":129,"mode":0,"filament":"",
        "temp":0,"duration":0,"humidity":0,"rotate_tray":false,"cooling_temp":0,"close_power_conflict":false}})"));

    // Types matter to the firmware's parser: numbers stay numbers, booleans stay booleans.
    const json j = build_start("1", 3, "PETG", 65, 12, false, 60);
    CHECK(j["print"]["ams_id"].is_number_integer());
    CHECK(j["print"]["mode"].is_number_integer());
    CHECK(j["print"]["rotate_tray"].is_boolean());
    CHECK(j["print"]["sequence_id"].is_string());
    CHECK(j["print"].size() == 11);
}

TEST_CASE("A 36 hour or 72 hour start keeps the same payload fields", "[AmsDrying]")
{
    using namespace AmsDrying;
    const int N3F = AmsDual::UNIT_N3F, N3S = AmsDual::UNIT_N3S;

    const json h36 = start_command("1", 0, N3F, "PLA", 45, 36, false, false, {});
    REQUIRE_FALSE(h36.is_null());
    CHECK(h36["print"]["duration"] == 36);
    CHECK(h36["print"]["command"] == "ams_filament_drying");
    CHECK(h36["print"]["mode"] == 1);

    const json h72 = start_command("2", 128, N3S, "PLA", 45, 72, true, false, in_slot("PLA"));
    REQUIRE_FALSE(h72.is_null());
    CHECK(h72["print"]["duration"] == 72);
    CHECK(h72["print"]["ams_id"] == 128);

    CHECK(start_command("3", 0, N3F, "PLA", 45, 0, false, false, {}).is_null());
    CHECK(start_command("4", 0, N3F, "PLA", 45, 73, false, false, {}).is_null());
    CHECK(start_command("5", 128, N3S, "PLA", 45, 73, false, false, {}).is_null());
    // Firmware that still caps at 24 h: no start command for 36 h.
    CHECK(start_command("6", 0, N3F, "PLA", 45, 36, false, false, {}, 24).is_null());
    CHECK_FALSE(start_command("7", 0, N3F, "PLA", 45, 24, false, false, {}, 24).is_null());
}

TEST_CASE("A firmware hour cap is read from the unit report and kept across partial pushes", "[AmsDrying]")
{
    using namespace AmsDrying;
    DryState st;
    parse_dry_fields(json::parse(R"({"id":"0","dry_max_duration":24})"), st);
    CHECK(st.firmware_max_hours == 24);
    parse_dry_fields(json::parse(R"({"id":"0","humidity":"3"})"), st);
    CHECK(st.firmware_max_hours == 24);
    parse_dry_fields(json::parse(R"({"dry_setting":{"dry_max_hours":"36"}})"), st);
    CHECK(st.firmware_max_hours == 36); // a later report with its own cap replaces the previous one
    CHECK(reported_max_hours(json::parse(R"({"dry_max_duration":24})")) == 24);
    CHECK(reported_max_hours(json::parse(R"({"ams":[]})")) == 0);
}

TEST_CASE("AMS 3H is nine slots and AMS 3P is seven", "[AmsDual][AmsTypes]")
{
    using namespace Slic3r::GUI::AmsTypes;
    CHECK(RACK_A == 6);
    CHECK(RACK_B == 7);
    CHECK(is_rack_ams(RACK_A));
    CHECK(is_rack_ams(RACK_B));
    CHECK(can_auto_feed(RACK_A));
    CHECK_FALSE(can_auto_feed(RACK_B));
    CHECK_FALSE(can_auto_retract(RACK_A));
    CHECK_FALSE(can_auto_retract(RACK_B));

    CHECK(display_name(RACK_A) == "AMS 3H");
    CHECK(display_name(RACK_B) == "AMS 3P");
    CHECK(rack_slot_where(RACK_A, 0) == "AMS 3H slot 1");
    CHECK(rack_slot_where(RACK_B, 6) == "AMS 3P slot 7");

    CHECK(tray_bit(RACK_A, 32, 0) == 28);
    CHECK(tray_bit(RACK_A, 32, 8) == 36);
    CHECK(tray_bit(RACK_B, 32, 0) == 37);
    CHECK(tray_bit(RACK_B, 32, 6) == 43);
    CHECK(mapping_tray_index(RACK_A, 32, 8) == 36);
    CHECK(mapping_tray_index(RACK_B, 32, 6) == 43);
    CHECK(rack_tray_label(28) == "1");
    CHECK(rack_tray_label(36) == "9");
    CHECK(rack_tray_label(37) == "1");
    CHECK(rack_tray_label(43) == "7");

    CHECK(mapping_container_width_dip(9) == 9 * 54 + 20);
    CHECK(mapping_container_width_dip(7) == 7 * 54 + 20);
    CHECK(mapping_container_width_dip(4) == 230);

    CHECK(rack_preview_rows(RACK_A, 9).empty());
    CHECK(rack_preview_rows(RACK_B, 7) == std::vector<std::vector<int>>({{1, 3, 5}, {0, 2, 4, 6}}));
    CHECK(rack_preview_rows(RACK_B, 9).empty());
    CHECK(rack_preview_rows(RACK_B, 6).empty());
    CHECK(rack_preview_rows(RACK_B, 8).empty());

    CHECK(is_rack_virtual_slot(247));
    CHECK(is_rack_virtual_slot(255));
    CHECK_FALSE(is_rack_virtual_slot(246));
}

TEST_CASE("AMS 3P two-row cubes are placed by slot id not list position", "[AmsDual][AmsTypes]")
{
    using namespace Slic3r::GUI::AmsTypes;
    CHECK(parse_rack_slot_id("0") == 0);
    CHECK(parse_rack_slot_id("6") == 6);
    CHECK(parse_rack_slot_id("63") == 63);
    CHECK(parse_rack_slot_id("64") == -1);
    CHECK(parse_rack_slot_id("") == -1);
    CHECK(parse_rack_slot_id("x") == -1);
    CHECK(parse_rack_slot_id("-1") == -1);

    const std::vector<int> out_of_order{5, 0, 6, 1, 2, 3, 4};
    CHECK(rack_preview_slot_index(out_of_order, 5) == 0);
    CHECK(rack_preview_slot_index(out_of_order, 0) == 1);
    CHECK(rack_preview_slot_index(out_of_order, 6) == 2);
    CHECK(rack_preview_slot_index(out_of_order, 4) == 6);

    const std::vector<int> missing{0, 1, 2, 3, 4, 6};
    CHECK(rack_preview_slot_index(missing, 5) == -1);
    CHECK(rack_preview_slot_index(missing, 6) == 5);
    CHECK(rack_preview_slot_index(missing, 64) == -1);
    CHECK(rack_preview_slot_index(missing, -1) == -1);
}
