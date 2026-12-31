// Per-nozzle process P9 (NozzleProcess.hpp / ToolSlots.hpp "P9", owner 2026-11-01): the H2C's rack slots as tools of their
// own. Slot ids and their storage, the selector's entries, filament -> slot pins and what a filament resolves to, per-filament
// process sources in the slicing config, the rack nozzle change between slots, the send-time check against the printer's
// reported rack, "Sync from printer", and the messages that name a slot. The preset-bundle part loads the shipped BBL H2C
// profiles.

#include <catch2/catch.hpp>

#include "libslic3r/BambuDualNozzleSync.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/MultiNozzleUtils.hpp"
#include "libslic3r/NozzleOverride.hpp"
#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/NozzleStripModel.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ToolSlots.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

bool has(const std::string &text, const std::string &part) { return text.find(part) != std::string::npos; }

// An H2C-like printer: left 0.4, right 0.4 with the given rack (one text per extruder), three filaments, filament 1 on the left,
// 2 and 3 on the right.
DynamicPrintConfig h2c(const std::string &right_rack)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(3);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4, 0.4 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
    cfg.option<ConfigOptionInts>("filament_map", true)->values                  = { 1, 2, 2 };
    // The H2C's rack: one nozzle on the left, up to six on the right.
    cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 1, 6 }));
    if (!right_rack.empty())
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "", right_rack };
    return cfg;
}

double outer_wall_speed_of(const DynamicPrintConfig &cfg, unsigned int filament_idx)
{
    const auto *opt = cfg.option<ConfigOptionFloats>("outer_wall_speed");
    return get_value_at(cfg, *opt, ConfigFlowDomain::Process, filament_idx);
}

MultiNozzleUtils::NozzleInfo nozzle(int id, int extruder, const char *diameter)
{
    MultiNozzleUtils::NozzleInfo n;
    n.diameter    = diameter;
    n.volume_type = nvtStandard;
    n.extruder_id = extruder;
    n.group_id    = id;
    return n;
}

} // namespace

// ---- 1. Ids and storage -------------------------------------------------------------------------------------------

TEST_CASE("Rack size tool ids are T<extruder>:<size> and older readers ignore them", "[NozzleRackSlots][Ids]")
{
    CHECK(nozzle_size_group_id(1, 0.6) == "T2:0.6");
    CHECK(nozzle_size_group_id(0, 0.25) == "T1:0.25");
    size_t e = 9;
    double d = 9.;
    REQUIRE(parse_nozzle_size_group_id("T2:0.6", e, d));
    CHECK(e == 1);
    CHECK(d == Approx(0.6));
    CHECK_FALSE(parse_nozzle_size_group_id("T2", e, d));
    CHECK_FALSE(parse_nozzle_size_group_id("T2:", e, d));
    CHECK_FALSE(parse_nozzle_size_group_id("T2:x", e, d));
    CHECK_FALSE(parse_nozzle_size_group_id("T2:0", e, d));
    CHECK_FALSE(parse_nozzle_size_group_id("Left:0.4", e, d));
    // P8's reader of extruder ids rejects them: a build without P9 ignores them.
    CHECK(nozzle_tool_id_extruder("T2:0.6") == -1);
    CHECK(nozzle_tool_id_extruder("T2") == 1);
}

TEST_CASE("A rack size's changes round-trip in nozzle_process_edits next to the extruders'", "[NozzleRackSlots][Ids][Edits]")
{
    NozzleProcessEdits edits;
    edits["T2:0.6"].set_key_value("wall_loops", new ConfigOptionInt(5));
    edits["T1"].set_key_value("outer_wall_speed", new ConfigOptionFloats({ 77. }));
    const std::vector<std::string> stored = serialize_nozzle_process_edits(edits);
    REQUIRE(stored.size() == 2);
    const NozzleProcessEdits back = parse_nozzle_process_edits(stored);
    REQUIRE(back.count("T2:0.6") == 1);
    REQUIRE(back.count("T1") == 1);
    CHECK(back.at("T2:0.6").opt_int("wall_loops") == 5);
}

TEST_CASE("Rack size process choices are stored by tool id; bad entries are dropped", "[NozzleRackSlots][Ids]")
{
    std::map<std::string, std::string> names{ { "T2:0.6", "0.30mm Standard @BBL H2C 0.6 nozzle" }, { "T2:0.2", "0.10mm Standard @BBL H2C 0.2 nozzle" } };
    DynamicPrintConfig cfg;
    std::vector<std::string> stored = serialize_nozzle_slot_process_names(names);
    stored.push_back("T2\nnot a size tool id");
    stored.push_back("T2:0.8\n");
    stored.push_back("garbage");
    cfg.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings(stored));
    const std::map<std::string, std::string> back = nozzle_slot_process_names(cfg);
    CHECK(back == names);
}

// ---- 2. The selector's entries ----------------------------------------------------------------------------------

TEST_CASE("The selector groups an extruder's rack by nozzle size", "[NozzleRackSlots][Entries]")
{
    SECTION("no rack text: the machine's default rack (six of the right nozzle's size), so one entry per extruder, as in P8")
    {
        const std::vector<NozzleToolEntry> entries = nozzle_tool_entries(h2c(""));
        REQUIRE(entries.size() == 2);
        CHECK(entries[1].slot == 0);
        CHECK(nozzle_slot_tools(h2c("")).empty());
        CHECK(rack_slot_count(h2c(""), 1) == 6);
        CHECK(rack_slot_count(h2c(""), 0) == 0);
        DynamicPrintConfig no_rack = h2c("");
        no_rack.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 1, 1 }));
        CHECK(rack_slot_count(no_rack, 1) == 0);
    }
    SECTION("a rack of one size is the extruder itself: Right 0.4, nothing more")
    {
        CHECK(nozzle_slot_tools(h2c("0.4")).empty());
        CHECK(nozzle_slot_tools(h2c("0.4, 0.4, 0.4, 0.4, 0.4, 0.4")).empty());
        CHECK(nozzle_tool_entries(h2c("0.4, 0.4, 0.4")).size() == 2);
    }
    SECTION("Left, Right (its mounted size), then each other size of the rack once, in rack order")
    {
        const DynamicPrintConfig           cfg     = h2c("0.4, 0.4, 0.2, 0.6:high_flow, 0.2");
        const std::vector<NozzleToolEntry> entries = nozzle_tool_entries(cfg);
        REQUIRE(entries.size() == 4);
        CHECK(entries[0].extruder == 0);
        CHECK(entries[0].slot == 0);
        CHECK(entries[1].extruder == 1);
        CHECK(entries[1].slot == 0);
        CHECK(entries[1].diameter == Approx(0.4));
        CHECK(entries[2].slot == 1);
        CHECK(entries[2].diameter == Approx(0.2));
        CHECK(nozzle_tool_entry_id(entries[3]) == "T2:0.6");
        CHECK(has(nozzle_tool_entry_name(cfg, entries[3]), "0.6"));
        CHECK(nozzle_slot_tools(cfg).size() == 2);
        CHECK(rack_summary(extruder_rack_nozzles(cfg)[1]) == "2 x 0.4, 2 x 0.2, 1 x 0.6");
    }
    SECTION("the project's rack sizes win over the printer preset's")
    {
        DynamicPrintConfig cfg = h2c("0.4, 0.4");
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4, 0.6, 0.8" };
        const std::vector<NozzleToolEntry> slots = nozzle_slot_tools(cfg);
        REQUIRE(slots.size() == 2);
        CHECK(slots[1].diameter == Approx(0.8));
        // An empty project text keeps the preset's rack.
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "", "" };
        CHECK(nozzle_slot_tools(cfg).empty());
    }
}

TEST_CASE("A U1 has no rack: Plate + T1..T4, even with a rack text left over from an H2C project", "[NozzleRackSlots][Entries][U1]")
{
    // Owner hand test 2026-11-02: the U1 selector read "T1 0.2 | T2 slot 1 0.4 | ...".
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(4);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.2, 0.4, 0.6, 0.8 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4,0.4,0.4,0.4,0.4" };
    const std::vector<NozzleToolEntry> entries = nozzle_tool_entries(cfg);
    REQUIRE(entries.size() == 4);
    for (size_t e = 0; e < 4; ++e) {
        CHECK(entries[e].extruder == e);
        CHECK(entries[e].slot == 0);
        CHECK(nozzle_tool_entry_id(entries[e]) == "T" + std::to_string(e + 1));
    }
    CHECK(nozzle_slot_tools(cfg).empty());
    CHECK(rack_slot_count(cfg, 1) == 0);
    CHECK(nozzle_filament_group_id(cfg, 2).empty());
}

// ---- 3. Filament -> slot -----------------------------------------------------------------------------------------

TEST_CASE("A filament pinned to a rack slot prints with that slot's size and process", "[NozzleRackSlots][Pins]")
{
    DynamicPrintConfig cfg = h2c("0.4, 0.4, 0.2, 0.6");
    // Unpinned: the first slot of the size it prints with.
    CHECK(filament_rack_slot(cfg, 1) == 0); // the left extruder shows no slots
    CHECK(filament_rack_slot(cfg, 2) == 1);
    CHECK(filament_rack_slot(cfg, 3) == 1);
    // A size pin (P4) picks the first slot of that size.
    cfg.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true)->values = { 0., 0., 0.6 };
    CHECK(filament_rack_slot(cfg, 3) == 4);
    // A slot pin: that slot, and its size.
    cfg.option<ConfigOptionFloats>("filament_rack_nozzle_diameter")->values = { 0. };
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 2, 3 };
    CHECK(filament_rack_slot_in_effect(cfg, 2) == 2);
    CHECK(filament_rack_slot(cfg, 2) == 2);
    CHECK(filament_rack_slot(cfg, 3) == 3);
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(cfg), 3) == Approx(0.2));
    PrintConfig print_config;
    print_config.apply(cfg, true);
    CHECK(nozzle_diameter_for_filament(print_config, 3) == Approx(0.2));
    CHECK(validate_rack_nozzle_diameters(print_config, { 0, 1, 2 }).empty());
    // A slot past the end of the rack is refused, naming the slot.
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0, 0, 7 };
    print_config.apply(cfg, true);
    const std::string error = validate_rack_nozzle_diameters(print_config, { 0, 1, 2 });
    CHECK(has(error, "Filament 3"));
    CHECK(has(error, "slot 7"));
    // Without a rack, slot pins do nothing.
    DynamicPrintConfig plain = h2c("");
    plain.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 1, 1 }));
    plain.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 2, 3 };
    CHECK(filament_rack_slot(plain, 2) == 0);
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(plain), 3) == Approx(0.4));
}

TEST_CASE("Slot pins are stored as { 0 } when nothing is pinned", "[NozzleRackSlots][Pins]")
{
    CHECK(store_filament_rack_slot({ 0 }, 1, 3, 2) == std::vector<int>{ 0, 2, 0 });
    CHECK(store_filament_rack_slot({ 0, 2, 0 }, 1, 3, 0) == std::vector<int>{ 0 });
    CHECK(store_filament_rack_slot({}, 0, 2, -4) == std::vector<int>{ 0 });
}

// ---- 4. Per-filament processes in the slicing config ---------------------------------------------------------------

TEST_CASE("A rack slot's own process reaches only the filaments on that slot", "[NozzleRackSlots][Fill]")
{
    DynamicPrintConfig cfg = h2c("0.4, 0.4, 0.6");
    cfg.option<ConfigOptionFloats>("outer_wall_speed", true)->values = { 200. };
    cfg.set_key_value("wall_loops", new ConfigOptionInt(2));
    DynamicPrintConfig slot_process = cfg;
    slot_process.option<ConfigOptionFloats>("outer_wall_speed")->values = { 77. };
    slot_process.set_key_value("wall_loops", new ConfigOptionInt(5));
    slot_process.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(0.66, false));

    // Filament 3 on the 0.6 (slot 3), filament 2 on the mounted 0.4 (the plate's).
    const std::vector<const DynamicPrintConfig *> sources{ nullptr, nullptr };
    const std::vector<const DynamicPrintConfig *> filament_sources{ nullptr, nullptr, &slot_process };
    REQUIRE(fill_nozzle_process_slots(cfg, sources, &filament_sources));

    CHECK(outer_wall_speed_of(cfg, 0) == Approx(200.));
    CHECK(outer_wall_speed_of(cfg, 1) == Approx(200.));
    CHECK(outer_wall_speed_of(cfg, 2) == Approx(77.));
    const auto *own = cfg.option<ConfigOptionInts>("nozzle_filament_process_slot");
    REQUIRE(own != nullptr);
    REQUIRE(own->values.size() == 3);
    CHECK(own->values[0] == -1);
    CHECK(own->values[1] == -1);
    CHECK(own->values[2] >= 0);
    // The layout keeps running 1, .., 2, ..: the added slots follow extruder 2's.
    const std::vector<int> ids = cfg.option<ConfigOptionInts>("print_extruder_id")->values;
    CHECK(std::is_sorted(ids.begin(), ids.end()));
    CHECK(ids[size_t(own->values[2])] == 2);
    // Region settings and widths per filament.
    const std::vector<std::string> &regions = cfg.option<ConfigOptionStrings>("nozzle_region_values")->values;
    REQUIRE(regions.size() == 3);
    CHECK(has(regions[2], "wall_loops = 5"));
    CHECK(has(regions[1], "wall_loops = 2"));
    const auto *widths = cfg.option<ConfigOptionFloatsOrPercents>("nozzle_outer_wall_line_width");
    REQUIRE(widths != nullptr);
    REQUIRE(widths->values.size() == 3);
    CHECK(widths->values[2].value == Approx(0.66));
}

TEST_CASE("Per-filament sources equal to their extruders' fill exactly what P8 fills", "[NozzleRackSlots][Fill][Identity]")
{
    DynamicPrintConfig base = h2c("");
    base.option<ConfigOptionFloats>("outer_wall_speed", true)->values = { 200. };
    DynamicPrintConfig right = base;
    right.option<ConfigOptionFloats>("outer_wall_speed")->values = { 90. };
    const std::vector<const DynamicPrintConfig *> sources{ nullptr, &right };

    DynamicPrintConfig p8 = base;
    REQUIRE(fill_nozzle_process_slots(p8, sources));
    DynamicPrintConfig p9 = base;
    const std::vector<const DynamicPrintConfig *> filament_sources{ nullptr, &right, &right };
    REQUIRE(fill_nozzle_process_slots(p9, sources, &filament_sources));
    CHECK(p8.diff(p9).empty());
    CHECK(p9.option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
    CHECK(outer_wall_speed_of(p9, 2) == Approx(90.));
}

// ---- 5. The rack nozzle change between slots ----------------------------------------------------------------------

TEST_CASE("Filaments pinned to different rack slots print on different nozzles, with a rack nozzle change between them", "[NozzleRackSlots][GCode]")
{
    // A rack of three 0.4 nozzles: one size, so only the slot pins tell the filaments apart.
    DynamicPrintConfig cfg = h2c("0.4, 0.4, 0.4");
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 1, 3 };
    cfg.option<ConfigOptionInts>("physical_extruder_map", true)->values     = { 1, 0 };
    PrintConfig print_config;
    print_config.apply(cfg, true);

    // build_nozzle_list's order: the left nozzle, then the right's three 0.4 nozzles.
    const std::vector<MultiNozzleUtils::NozzleInfo> list{ nozzle(0, 0, "0.4"), nozzle(1, 1, "0.4"), nozzle(2, 1, "0.4"), nozzle(3, 1, "0.4") };
    CHECK(rack_slot_nozzle_index(print_config, list, 1, 1) == 1);
    CHECK(rack_slot_nozzle_index(print_config, list, 1, 3) == 3);
    CHECK(rack_slot_nozzle_index(print_config, list, 1, 4) == -1);
    CHECK(rack_slot_nozzle_index(print_config, list, 0, 1) == -1);

    // The engine put filaments 2 and 3 on the same right nozzle (it saves a nozzle change); the pins move them apart.
    const std::vector<unsigned int> used{ 0, 1, 2 };
    std::vector<int>                map{ 0, 1, 1 };
    CHECK(pin_rack_nozzle_diameters(print_config, list, used, map) == 1);
    CHECK(map == std::vector<int>{ 0, 1, 3 });
    const auto result = MultiNozzleUtils::LayeredNozzleGroupResult::create(map, list, used);
    REQUIRE(result);
    const auto n2 = result->get_nozzle_for_filament(1);
    const auto n3 = result->get_nozzle_for_filament(2);
    REQUIRE(n2);
    REQUIRE(n3);
    CHECK(n2->extruder_id == n3->extruder_id);
    CHECK(n2->group_id != n3->group_id);
    // The block GCode::nozzle_change_gcode() writes for that change: same extruder, so the M632 / M633 rack interlock, and the
    // pre-cool names the right extruder's PHYSICAL id (physical_extruder_map [1, 0]).
    const std::string block = format_nozzle_change_block(1, 2, n2->group_id, n3->group_id, n2->extruder_id != n3->extruder_id,
                                                         result->is_support_dynamic_nozzle_map(), 180,
                                                         print_config.physical_extruder_map.get_at(n2->extruder_id));
    CHECK(has(block, "M632 S2 M N"));
    CHECK(has(block, "M104 T0 S180 N0"));
    CHECK(has(block, "M633"));

    // Pinned to one slot: one nozzle, no nozzle change between them.
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0, 2, 2 };
    print_config.apply(cfg, true);
    std::vector<int> same{ 0, 1, 3 };
    pin_rack_nozzle_diameters(print_config, list, used, same);
    CHECK(same == std::vector<int>{ 0, 2, 2 });

    // No pins on a rack of one size: the engine's map is left alone (P4 / P8 behaviour).
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0 };
    print_config.apply(cfg, true);
    std::vector<int> untouched{ 0, 1, 1 };
    CHECK(pin_rack_nozzle_diameters(print_config, list, used, untouched) == 0);
    CHECK(untouched == std::vector<int>{ 0, 1, 1 });
}

// ---- 6. Send-time check and "Sync from printer" -------------------------------------------------------------------

TEST_CASE("Sending refuses rack slots the printer's rack cannot serve, naming the slots", "[NozzleRackSlots][Send]")
{
    DynamicPrintConfig cfg = h2c("0.4, 0.4, 0.6");
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 1, 3 };
    const std::vector<RackSlotUse> uses = rack_slots_in_use(cfg, { 0, 1, 2 });
    REQUIRE(uses.size() == 2);
    CHECK(uses[0].slot == 1);
    CHECK(uses[1].slot == 3);
    CHECK(uses[1].diameter == Approx(0.6));

    // The printer's right extruder has 0.4 nozzles only.
    std::vector<std::string> problems = rack_slot_send_problems(cfg, uses, { { 0.4 }, { 0.4, 0.4, 0.2 } });
    REQUIRE(problems.size() == 1);
    CHECK(has(problems[0], "slot 3"));
    CHECK(has(problems[0], "0.6 mm"));
    CHECK(has(problems[0], "0.4, 0.4, 0.2"));
    // It has the 0.6: fine.
    CHECK(rack_slot_send_problems(cfg, uses, { { 0.4 }, { 0.4, 0.6 } }).empty());
    // Nothing reported for the extruder: never a problem.
    CHECK(rack_slot_send_problems(cfg, uses, { { 0.4 }, {} }).empty());

    // Two slots of one size pinned need two nozzles of it.
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0, 1, 2 };
    problems = rack_slot_send_problems(cfg, rack_slots_in_use(cfg, { 0, 1, 2 }), { { 0.4 }, { 0.4, 0.6 } });
    REQUIRE(problems.size() == 1);
    CHECK(has(problems[0], "slot 1"));
    CHECK(has(problems[0], "slot 2"));
    CHECK(has(problems[0], "2 separate 0.4 mm"));
    // Unpinned filaments of one size share a nozzle.
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0 };
    CHECK(rack_slot_send_problems(cfg, rack_slots_in_use(cfg, { 0, 1, 2 }), { { 0.4 }, { 0.4, 0.6 } }).empty());
}

TEST_CASE("Sync from printer: the mounted nozzle then the rack positions become the project's rack slots", "[NozzleRackSlots][Sync]")
{
    DualNozzleSync::PrinterState state;
    state.physical_extruder_map = { 1, 0 }; // logical right (1) is physical 0
    auto add = [&state](int pos, const char *d, bool normal) {
        DualNozzleSync::PrinterNozzle n;
        n.pos      = pos;
        n.diameter = d;
        n.normal   = normal;
        state.nozzles.push_back(n);
    };
    add(0, "0.4", true);         // mounted on the right
    add(1, "0.4", true);         // mounted on the left
    add(0x12, "0.2", true);      // rack position 2
    add(0x10, "0.6", true);      // rack position 0
    add(0x11, "0.8", false);     // rack position 1: not usable
    const std::vector<std::vector<double>> layout = reported_rack_layout(state, 2);
    REQUIRE(layout.size() == 2);
    CHECK(layout[0].empty());
    CHECK(layout[1] == std::vector<double>{ 0.4, 0.6, 0.2 });
    const std::vector<std::string> texts = rack_override_from_reported(layout, { "", "" });
    CHECK(texts == std::vector<std::string>{ "", "0.4,0.6,0.2" });
    // A printer without rack nozzles changes nothing.
    CHECK(rack_override_from_reported({ {}, {} }, { "", "" }).empty());
}

// ---- 7. Messages that name the slot -------------------------------------------------------------------------------

TEST_CASE("Validation messages name the rack slot", "[NozzleRackSlots][Validate]")
{
    DynamicPrintConfig cfg = h2c("0.4, 0.4, 0.2");
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 0, 3 };
    CHECK(nozzle_filament_tool_id(cfg, 3) == "T2:0.2");
    CHECK(nozzle_filament_group_id(cfg, 3) == "T2:0.2");
    CHECK(nozzle_filament_tool_id(cfg, 2) == "T2"); // on the mounted size: the extruder's own process
    CHECK(nozzle_filament_tool_id(cfg, 1) == "T1");
    CHECK(has(nozzle_filament_tool_name(cfg, 3), "0.2"));
    const std::string layer = nozzle_layer_height_error(cfg, 3, false, 0.28, 0.2);
    CHECK(has(layer, "T2 0.2"));
    CHECK(has(layer, "0.2 mm"));
    const std::string missing = nozzle_size_group_missing_error(cfg, 1, 0.2);
    CHECK(has(missing, "T2 0.2"));
    CHECK(has(missing, "0.2 mm"));
}

// ---- 8. The preset bundle (shipped BBL H2C profiles) --------------------------------------------------------------

namespace {

PresetBundle &bbl_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("nozzle_rack_slots_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

PresetBundle &h2c_bundle(const std::vector<std::string> &rack_override)
{
    PresetBundle &b = bbl_bundle();
    b.end_nozzle_tool_view();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2C", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    if (b.filament_presets.size() != 3)
        b.set_num_filaments(3);
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2, 2 };
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
    b.project_config.option<ConfigOptionStrings>("nozzle_process_edits", true)->values.clear();
    b.project_config.option<ConfigOptionStrings>("nozzle_slot_process_presets", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0 };
    b.set_nozzle_diameter_override({ 0. });
    b.set_rack_nozzle_override(rack_override);
    return b;
}

} // namespace

TEST_CASE("H2C: rack sizes are tools of the preset bundle with their own picked process", "[NozzleRackSlots][PresetBundle]")
{
    SECTION("without a rack the tools are the two extruders, and nothing P9 reaches the slicing config")
    {
        PresetBundle &b = h2c_bundle({});
        CHECK(b.nozzle_tool_count() == 2);
        CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1 });
        const DynamicPrintConfig full = b.full_config();
        CHECK(full.option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
        CHECK(full.option<ConfigOptionStrings>("nozzle_slot_process_missing")->values.empty());
    }
    SECTION("Left, Right 0.4, Right 0.6: the 0.6 gets the H2C 0.6 process, and the filament pinned to its slot prints with it")
    {
        PresetBundle &b = h2c_bundle({ "", "0.4,0.4,0.6" });
        CHECK(b.nozzle_tool_count() == 3);
        CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1, 2 });
        const PresetBundle::NozzleToolRef slot3 = b.nozzle_tool_ref(2);
        REQUIRE(slot3.valid);
        CHECK(slot3.id == "T2:0.6");
        CHECK(slot3.diameter == Approx(0.6));
        CHECK(b.nozzle_tool_index("T2:0.6") == 2);
        CHECK(b.nozzle_tool_index("T2:0.8") == -1);
        CHECK(has(b.nozzle_tool_name(2), "0.6"));
        // Right (0.4) follows the plate; Right 0.6 gets the 0.6 system process of the plate's kind.
        CHECK(b.nozzle_tool_process_info(1).kind == PresetBundle::NozzleToolProcessKind::FollowsPlate);
        const PresetBundle::NozzleToolProcess info = b.nozzle_tool_process_info(2);
        CHECK(info.kind == PresetBundle::NozzleToolProcessKind::AutoPicked);
        CHECK(has(info.name, "0.6 nozzle"));

        REQUIRE(b.set_filament_rack_slot(2, 3));
        const DynamicPrintConfig full = b.full_config();
        CHECK(filament_rack_slot(full, 3) == 3);
        CHECK(nozzle_diameter_for_filament(full, 3) == Approx(0.6));
        const auto *own = full.option<ConfigOptionInts>("nozzle_filament_process_slot");
        REQUIRE(own->values.size() == 3);
        CHECK(own->values[0] == -1);
        CHECK(own->values[1] == -1);
        CHECK(own->values[2] >= 0);
        const Preset *picked = b.prints.find_preset(info.name, false);
        REQUIRE(picked != nullptr);
        // Filament 3 reads one of the picked process's own values (its layout's slot for the right extruder).
        const std::vector<double> &own_speeds = picked->config.option<ConfigOptionFloats>("outer_wall_speed")->values;
        const double               got        = outer_wall_speed_of(full, 2);
        CHECK(std::any_of(own_speeds.begin(), own_speeds.end(), [got](double v) { return std::abs(v - got) < 1e-6; }));
        b.set_filament_rack_slot(2, 0);
    }
    SECTION("a rack size's choice and changes are kept by its id, and go when the size goes")
    {
        PresetBundle &b = h2c_bundle({ "", "0.4,0.4,0.6" });
        REQUIRE(b.set_nozzle_process(2, "0.24mm Balanced Strength @BBL H2C 0.6 nozzle"));
        CHECK(b.nozzle_tool_selection(2) == "0.24mm Balanced Strength @BBL H2C 0.6 nozzle");
        CHECK(nozzle_slot_process_names(b.project_config).count("T2:0.6") == 1);
        // A 0.4 process does not fit the 0.6 slot.
        const Preset *p04 = b.prints.find_preset("0.20mm Standard @BBL H2C", false);
        REQUIRE(p04 != nullptr);
        CHECK_FALSE(b.nozzle_process_fits(*p04, 2));
        // The tool view: the size tool's profile is shown, an edit is stored under T2:0.6.
        REQUIRE(b.begin_nozzle_tool_view(2));
        CHECK(b.prints.get_selected_preset_name() == "0.24mm Balanced Strength @BBL H2C 0.6 nozzle");
        b.prints.get_edited_preset().config.set_key_value("wall_loops", new ConfigOptionInt(7));
        b.nozzle_tool_view_sync();
        b.end_nozzle_tool_view();
        CHECK(b.nozzle_process_edits_map().count("T2:0.6") == 1);
        CHECK(b.prints.get_selected_preset_name() == "0.20mm Standard @BBL H2C");
        // "Use one process": every choice and change goes.
        {
            const std::vector<std::string> keep  = b.project_config.option<ConfigOptionStrings>("nozzle_slot_process_presets")->values;
            const std::vector<std::string> edits = b.project_config.option<ConfigOptionStrings>("nozzle_process_edits")->values;
            CHECK(b.clear_nozzle_processes());
            CHECK(nozzle_slot_process_names(b.project_config).empty());
            CHECK(b.nozzle_process_edits_map().empty());
            CHECK_FALSE(b.clear_nozzle_processes());
            b.project_config.option<ConfigOptionStrings>("nozzle_slot_process_presets")->values = keep;
            b.project_config.option<ConfigOptionStrings>("nozzle_process_edits")->values        = edits;
        }
        // The rack loses its 0.6: that size's choice and changes are dropped.
        b.set_rack_nozzle_override({ "", "0.4,0.4" });
        CHECK(nozzle_slot_process_names(b.project_config).empty());
        CHECK(b.nozzle_process_edits_map().count("T2:0.6") == 0);
        b.set_rack_nozzle_override({});
    }
    SECTION("what the Extruder pages and the sidebar read for the stock H2C (owner crash report on Extruder 2)")
    {
        PresetBundle &b = h2c_bundle({});
        // The stock preset declares no rack; its rack count is a nullable vector.
        const DynamicPrintConfig sized  = b.printer_config_with_project_sizes();
        const auto              *counts = dynamic_cast<const ConfigOptionIntsNullable *>(sized.option("extruder_max_nozzle_count"));
        REQUIRE(counts != nullptr);
        REQUIRE(counts->values.size() == 2);
        CHECK(counts->values[1] > 1);
        const auto racks = extruder_rack_nozzles(sized);
        REQUIRE(racks.size() == 2);
        // Owner hand test 2026-11-03: with no rack text the right extruder shows its full rack, six of its nozzle size.
        CHECK(racks[0].empty());
        REQUIRE(racks[1].size() == 6);
        for (const RackNozzle &n : racks[1])
            CHECK(n.diameter == Approx(0.4));
        for (size_t e = 0; e < 2; ++e) {
            CHECK(b.rack_nozzle_override(e).empty());
            CHECK(validate_rack_nozzle_text(b.rack_nozzle_override(e), b.effective_nozzle_diameters()[e]).empty());
        }
        // Out of range and odd texts are taken without harm.
        CHECK_FALSE(b.set_rack_nozzle_override(5, "0.4,0.6"));
        CHECK(b.set_rack_nozzle_override(1, " 0.4, x, 0.6 "));
        CHECK(b.nozzle_tool_count() == 3);
        CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1, 2 });
        CHECK(b.set_rack_nozzle_override(1, ""));
        CHECK(b.nozzle_tool_count() == 2);
    }
}

TEST_CASE("Every per-extruder value the Extruder N pages read exists for N = 1, 2 on the stock H2D and H2C", "[NozzleRackSlots][PresetBundle][Pages]")
{
    // Owner crash report 2026-11-02 (H2C Printer settings > Extruder 2). What the Extruder N page and its P4..P9 rows read, for
    // each extruder of the stock two-extruder Bambu presets, without a value missing or a read past a vector's end.
    PresetBundle &b = bbl_bundle();
    for (const char *printer : { "Bambu Lab H2C 0.4 nozzle", "Bambu Lab H2D 0.4 nozzle" }) {
        INFO(printer);
        b.end_nozzle_tool_view();
        REQUIRE(b.printers.select_preset_by_name(printer, true));
        b.update_compatible(PresetSelectCompatibleType::Never);
        const DynamicPrintConfig &cfg   = b.printers.get_edited_preset().config;
        const DynamicPrintConfig  sized = b.printer_config_with_project_sizes();
        const size_t              n     = cfg.option<ConfigOptionFloats>("nozzle_diameter")->values.size();
        REQUIRE(n == 2);
        for (size_t e = 0; e < n; ++e) {
            INFO("extruder " << e + 1);
            for (const std::string &key : print_config_def.extruder_option_keys()) {
                const auto *opt = dynamic_cast<const ConfigOptionVectorBase *>(cfg.option(key));
                if (opt == nullptr)
                    continue;
                INFO(key);
                CHECK(opt->size() > 0);
                // What a page field reads for its index (ConfigOptionVector::get_at falls back to the first value).
                const std::vector<std::string> values = opt->vserialize();
                CHECK_FALSE(values.empty());
            }
            // P4..P9 reads of the Extruder page and the sidebar for this extruder.
            CHECK_NOTHROW(rack_slot_count(sized, e));
            CHECK_NOTHROW(extruder_has_nozzle_rack(sized, e));
            CHECK_NOTHROW(validate_rack_nozzle_text(b.rack_nozzle_override(e), b.effective_nozzle_diameters()[e]));
            CHECK(e < b.effective_nozzle_diameters().size());
            CHECK(e < b.preset_nozzle_diameters().size());
        }
        CHECK(extruder_has_nozzle_rack(sized, 1) == (std::string(printer).find("H2C") != std::string::npos));
        CHECK_FALSE(extruder_has_nozzle_rack(sized, 0));
        CHECK(nozzle_tool_entries(sized).size() == 2);
    }
}

TEST_CASE("H2C/H2D side pins are per filament: pinning one never changes another", "[NozzleRackSlots][Sides]")
{
    // Owner hand test 2026-11-02: setting filament 3 to Left showed L on all four filaments, Auto cleared all four.
    std::vector<int> pins = { 0 };
    pins = set_filament_side_pin(pins, 2, 4, 1); // filament 3 -> Left
    CHECK(pins == std::vector<int>{ 0, 0, 1, 0 });
    pins = set_filament_side_pin(pins, 0, 4, 2); // filament 1 -> Right
    CHECK(pins == std::vector<int>{ 2, 0, 1, 0 });
    pins = set_filament_side_pin(pins, 2, 4, 0); // filament 3 -> Auto: filament 1 keeps Right
    CHECK(pins == std::vector<int>{ 2, 0, 0, 0 });
    pins = set_filament_side_pin(pins, 0, 4, 0);
    CHECK(pins == std::vector<int>{ 0 }); // nothing pinned: the unused value
    CHECK(set_filament_side_pin({ 0 }, 1, 2, 7) == std::vector<int>{ 0 });

    // The plate's manual map: pinned filaments on their side, the others where the grouping put them.
    const std::vector<int> auto_map = { 1, 2, 2, 1 };
    CHECK(manual_filament_map_from_pins({ 0 }, auto_map, 4).empty());
    CHECK(manual_filament_map_from_pins({ 0, 0, 1, 0 }, auto_map, 4) == std::vector<int>{ 1, 2, 1, 1 });
    CHECK(manual_filament_map_from_pins({ 2, 0, 0, 0 }, auto_map, 4) == std::vector<int>{ 2, 2, 2, 1 });
    // No grouping known: unpinned filaments on the left.
    CHECK(manual_filament_map_from_pins({ 0, 2 }, {}, 3) == std::vector<int>{ 1, 2, 1 });
}

TEST_CASE("The side a filament is set to: its own setting, then the plate's map, then the project's", "[NozzleRackSlots][Sides]")
{
    const std::vector<int> project{ 1, 1, 2, 2 };
    CHECK(filament_map_from_hand_set_sides({ 0 }, {}, project, 4).empty()); // nothing set by hand: the grouping decides
    CHECK(filament_map_from_hand_set_sides({}, {}, {}, 4).empty());
    CHECK(filament_map_from_hand_set_sides({ 2, 0, 0, 0 }, {}, project, 4) == std::vector<int>{ 2, 1, 2, 2 });
    CHECK(filament_map_from_hand_set_sides({ 0 }, { 2, 2, 1, 1 }, project, 4) == std::vector<int>{ 2, 2, 1, 1 });
    CHECK(filament_map_from_hand_set_sides({ 0, 0, 2, 0 }, { 2, 2, 1, 1 }, project, 4) == std::vector<int>{ 2, 2, 2, 1 });
    // A filament neither names: the project's map, and the left without one.
    CHECK(filament_map_from_hand_set_sides({ 2 }, { 1, 2 }, { 1, 1, 2 }, 4) == std::vector<int>{ 2, 2, 2, 1 });
    // Not a side: skipped.
    CHECK(hand_set_filament_side({ 7 }, { 2 }, 0) == 2);
    CHECK(hand_set_filament_side({ 0 }, { 0 }, 0) == 0);
    CHECK(hand_set_filament_side({}, {}, 3) == 0);
}

TEST_CASE("H2C: a filament set to the right gets the right rack's choices while the project's map still has it on the left",
          "[NozzleRackSlots][Sides][PresetBundle]")
{
    PresetBundle &b = h2c_bundle({ "", "0.4,0.4,0.6" });
    // The filament menu's question: how many rack slots, and which sizes, does this filament's side have?
    auto slots = [](const DynamicPrintConfig &full, unsigned int filament) { return rack_slot_count(full, nozzle_for_filament(full, filament)); };
    auto *pins = b.project_config.option<ConfigOptionInts>("filament_side_pin", true);

    for (size_t filaments : { size_t(3), size_t(1) }) { // one filament: by its number it would print on the left
        CAPTURE(filaments);
        b.set_num_filaments(unsigned(filaments));
        b.project_config.option<ConfigOptionInts>("filament_map", true)->values = std::vector<int>(filaments, 1);
        pins->values = { 0 };

        // Nothing set by hand: the project's config as it is.
        CHECK(b.hand_set_filament_sides({}).empty());
        CHECK(b.full_config_for_hand_set_sides({}) == b.full_config());
        CHECK(b.filament_nozzles_for_hand_set_sides({}) == b.filament_nozzles());
        CHECK(slots(b.full_config_for_hand_set_sides({}), 1) == 0);

        // Its own side setting.
        pins->values = set_filament_side_pin(pins->values, 0, filaments, 2);
        CHECK(slots(b.full_config(), 1) == 0); // the project's map alone: no menu (the fault)
        const DynamicPrintConfig by_pin = b.full_config_for_hand_set_sides({});
        CHECK(slots(by_pin, 1) == 3);
        CHECK(filament_rack_pin_choices(by_pin, 1).size() == 2);
        CHECK(b.filament_nozzles_for_hand_set_sides({})[0] == 1);

        // The plate's manual map; a side setting goes before it.
        pins->values = { 0 };
        CHECK(slots(b.full_config_for_hand_set_sides(std::vector<int>(filaments, 2)), 1) == 3);
        CHECK(b.filament_nozzles_for_hand_set_sides(std::vector<int>(filaments, 2)) == std::vector<size_t>(filaments, 1));
        pins->values = set_filament_side_pin(pins->values, 0, filaments, 1);
        CHECK(slots(b.full_config_for_hand_set_sides(std::vector<int>(filaments, 2)), 1) == 0);
    }

    // Side settings left over from an H2C project mean nothing on a one-extruder printer.
    pins->values = { 2, 0, 0 };
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab X1 Carbon 0.4 nozzle", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    CHECK(b.hand_set_filament_sides({ 2, 2, 2 }).empty());
    pins->values = { 0 };
    b.set_num_filaments(3);
}

// ---- Chip scope (owner hand test 2026-11-04, H2C 0.4 with a "0.8,0.4,0.4,0.4,0.4,0.6" rack, tests/h2c_mixedslice.3mf) ----------
// The per-filament values were filled for the project's global filament map (the last sliced one, 1,2,2,2) while the plate's own
// map (2,2,2,1) put filament 4 on the left 0.4: it kept the right 0.8's 0.82 mm walls, Print::validate refused it, and as the
// global map is only updated by a slice that succeeds the project could never slice again.

namespace {

std::vector<double> widths_of(const DynamicPrintConfig &cfg, const char *key)
{
    std::vector<double> out;
    if (const auto *opt = cfg.option<ConfigOptionFloatsOrPercents>(key))
        for (const FloatOrPercent &w : opt->values)
            out.push_back(w.value);
    return out;
}

std::vector<std::string> strings_of(const DynamicPrintConfig &cfg, const char *key)
{
    const auto *opt = cfg.option<ConfigOptionStrings>(key);
    return opt != nullptr ? opt->values : std::vector<std::string>();
}

// A two-extruder printer with a 0.4 left and a 0.8 right nozzle, mm widths of 0.42 on the plate, `filaments` filaments.
DynamicPrintConfig left04_right08(size_t filaments, const std::vector<int> &map)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_extruders(2);
    cfg.set_num_filaments(unsigned(filaments));
    cfg.option<ConfigOptionFloats>("nozzle_diameter")->values                   = { 0.4, 0.8 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material")->value       = false;
    cfg.option<ConfigOptionBool>("enable_prime_tower")->value                   = false;
    cfg.option<ConfigOptionFloats>("min_layer_height")->values                  = { 0.04, 0.04 };
    cfg.option<ConfigOptionFloats>("max_layer_height")->values                  = { 0.3, 0.6 };
    cfg.option<ConfigOptionFloat>("layer_height")->value                        = 0.2;
    cfg.option<ConfigOptionFloat>("initial_layer_print_height")->value          = 0.2;
    cfg.option<ConfigOptionString>("printer_variant", true)->value              = "0.4";
    cfg.option<ConfigOptionInts>("filament_map", true)->values                  = map;
    cfg.set_key_value("wall_loops", new ConfigOptionInt(2));
    for (const char *key : { "line_width", "inner_wall_line_width", "outer_wall_line_width", "sparse_infill_line_width",
                             "internal_solid_infill_line_width", "top_surface_line_width", "support_line_width", "initial_layer_line_width" })
        cfg.set_key_value(key, new ConfigOptionFloatOrPercent(0.42, false));
    return cfg;
}

// The right nozzle's own process: 0.82 mm lines and three walls.
DynamicPrintConfig right08_process(const DynamicPrintConfig &plate)
{
    DynamicPrintConfig right = plate;
    for (const char *key : { "line_width", "inner_wall_line_width", "outer_wall_line_width", "sparse_infill_line_width",
                             "internal_solid_infill_line_width", "top_surface_line_width", "support_line_width", "initial_layer_line_width" })
        right.set_key_value(key, new ConfigOptionFloatOrPercent(0.82, false));
    right.set_key_value("wall_loops", new ConfigOptionInt(3));
    return right;
}

} // namespace

TEST_CASE("Per-filament values record their tool and follow the plate's filament map", "[NozzleRackSlots][ChipScope]")
{
    SECTION("a filament the plate moves takes the values of another filament on its new nozzle")
    {
        DynamicPrintConfig       cfg   = left04_right08(3, { 1, 2, 2 });
        const DynamicPrintConfig right = right08_process(cfg);
        REQUIRE(fill_nozzle_process_slots(cfg, { nullptr, &right }));
        CHECK(strings_of(cfg, "nozzle_filament_tool") == std::vector<std::string>{ "T1", "T2", "T2" });
        CHECK(widths_of(cfg, "nozzle_inner_wall_line_width") == std::vector<double>{ 0.42, 0.82, 0.82 });
        // The plate's own map: filament 1 on the right, filament 3 on the left.
        cfg.option<ConfigOptionInts>("filament_map")->values = { 2, 2, 1 };
        REQUIRE(realign_nozzle_filament_values(cfg));
        CHECK(strings_of(cfg, "nozzle_filament_tool") == std::vector<std::string>{ "T2", "T2", "T1" });
        CHECK(widths_of(cfg, "nozzle_inner_wall_line_width") == std::vector<double>{ 0.82, 0.82, 0.42 });
        CHECK(widths_of(cfg, "nozzle_outer_wall_line_width") == std::vector<double>{ 0.82, 0.82, 0.42 });
        const std::vector<std::string> regions = strings_of(cfg, "nozzle_region_values");
        REQUIRE(regions.size() == 3);
        CHECK(has(regions[0], "wall_loops = 3"));
        CHECK(has(regions[2], "wall_loops = 2"));
        // Applying it again changes nothing (the GUI re-applies the same settings).
        CHECK_FALSE(realign_nozzle_filament_values(cfg));
        // The same map as the fill: nothing moves.
        DynamicPrintConfig same = left04_right08(3, { 1, 2, 2 });
        REQUIRE(fill_nozzle_process_slots(same, { nullptr, &right }));
        CHECK_FALSE(realign_nozzle_filament_values(same));
    }
    SECTION("no other filament was on the new nozzle: the plate's width for that nozzle")
    {
        DynamicPrintConfig       cfg   = left04_right08(3, { 2, 2, 2 });
        const DynamicPrintConfig right = right08_process(cfg);
        REQUIRE(fill_nozzle_process_slots(cfg, { nullptr, &right }));
        CHECK(widths_of(cfg, "nozzle_inner_wall_line_width") == std::vector<double>{ 0.82, 0.82, 0.82 });
        cfg.option<ConfigOptionInts>("filament_map")->values = { 2, 2, 1 };
        REQUIRE(realign_nozzle_filament_values(cfg));
        CHECK(widths_of(cfg, "nozzle_inner_wall_line_width") == std::vector<double>{ 0.82, 0.82, 0.42 });
        const std::vector<std::string> regions = strings_of(cfg, "nozzle_region_values");
        REQUIRE(regions.size() == 3);
        CHECK(has(regions[2], "wall_loops = 2"));
        CHECK_FALSE(has(regions[2], "wall_loops = 3"));
    }
    SECTION("stale arrays from a project file go when no tool has a process of its own any more")
    {
        DynamicPrintConfig cfg = left04_right08(3, { 1, 2, 2 });
        cfg.option<ConfigOptionFloats>("nozzle_diameter")->values = { 0.4, 0.4 };
        cfg.set_key_value("nozzle_inner_wall_line_width", new ConfigOptionFloatsOrPercents({ { 0.42, false }, { 0.82, false }, { 0.82, false } }));
        cfg.set_key_value("nozzle_region_values", new ConfigOptionStrings({ "wall_loops = 2", "wall_loops = 3", "wall_loops = 3" }));
        cfg.set_key_value("nozzle_filament_tool", new ConfigOptionStrings({ "T1", "T2", "T2" }));
        CHECK_FALSE(fill_nozzle_process_slots(cfg, { nullptr, nullptr }));
        CHECK(widths_of(cfg, "nozzle_inner_wall_line_width").empty());
        CHECK(strings_of(cfg, "nozzle_region_values").empty());
        CHECK(strings_of(cfg, "nozzle_filament_tool").empty());
        CHECK_FALSE(realign_nozzle_filament_values(cfg));
    }
}

TEST_CASE("On a two-nozzle Bambu printer the per-filament values follow any map as if they were filled for it", "[NozzleRackSlots][ChipScope]")
{
    const auto machine = [](const std::vector<int> &map) {
        DynamicPrintConfig cfg = left04_right08(map.size(), map);
        cfg.set_key_value("extruder_variant_list", new ConfigOptionStrings({ "Direct Drive Standard,Direct Drive High Flow",
                                                                            "Direct Drive Standard,Direct Drive High Flow" }));
        return cfg;
    };
    // Every map of three filaments, those that leave a nozzle empty among them.
    std::vector<std::vector<int>> maps;
    for (int i = 0; i < 8; ++i)
        maps.push_back({ 1 + (i & 1), 1 + ((i >> 1) & 1), 1 + ((i >> 2) & 1) });
    const DynamicPrintConfig right = right08_process(machine(maps.front()));
    for (const std::vector<int> &from : maps)
        for (const std::vector<int> &to : maps) {
            INFO("filled for " << from[0] << from[1] << from[2] << ", printed on " << to[0] << to[1] << to[2]);
            DynamicPrintConfig moved = machine(from), exact = machine(to);
            REQUIRE(fill_nozzle_process_slots(moved, { nullptr, &right }));
            REQUIRE(fill_nozzle_process_slots(exact, { nullptr, &right }));
            moved.option<ConfigOptionInts>("filament_map")->values = to;
            realign_nozzle_filament_values(moved);
            CHECK(moved.diff(exact) == t_config_option_keys());
        }
}

TEST_CASE("On an H2C with several rack sizes the per-filament values follow any map as if they were filled for it", "[NozzleRackSlots][ChipScope][RackDecision]")
{
    // Left and right size, and what filament 3 is pinned to: a size only the rack has, one both sides have, or nothing.
    struct Case { double left, right, pin; };
    const Case c = GENERATE(Case{ 0.4, 0.4, 0.6 }, Case{ 0.6, 0.4, 0.6 }, Case{ 0.4, 0.4, 0.4 }, Case{ 0.2, 0.4, 0. });
    // Whether the left nozzle, the right one and the rack's 0.6 have a process of their own.
    const int own = GENERATE(range(1, 8));
    DYNAMIC_SECTION(c.left << "/" << c.right << ", pin " << c.pin << ", processes " << own)
    {
        const auto machine = [&c](const std::vector<int> &map) {
            DynamicPrintConfig cfg = left04_right08(map.size(), map);
            cfg.set_key_value("nozzle_diameter", new ConfigOptionFloats({ c.left, c.right }));
            cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 1, 6 }));
            cfg.set_key_value("extruder_rack_nozzle_diameter", new ConfigOptionStrings({ "", "0.4,0.4,0.6" }));
            cfg.set_key_value("extruder_variant_list", new ConfigOptionStrings({ "Direct Drive Standard,Direct Drive High Flow",
                                                                                "Direct Drive Standard,Direct Drive High Flow" }));
            cfg.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
            cfg.set_key_value("filament_rack_nozzle_diameter", new ConfigOptionFloats({ 0., 0., c.pin }));
            return cfg;
        };
        std::vector<std::vector<int>> maps;
        for (int i = 0; i < 8; ++i)
            maps.push_back({ 1 + (i & 1), 1 + ((i >> 1) & 1), 1 + ((i >> 2) & 1) });
        const auto process = [&](int walls, double width, double speed) {
            DynamicPrintConfig cfg = machine(maps.front());
            cfg.set_key_value("wall_loops", new ConfigOptionInt(walls));
            cfg.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(width, false));
            cfg.option<ConfigOptionFloats>("outer_wall_speed", true)->values = { speed };
            return cfg;
        };
        const DynamicPrintConfig left = process(3, 0.45, 90.), right = process(4, 0.47, 80.), coarse = process(5, 0.66, 70.);
        const std::vector<const DynamicPrintConfig *> sources{ own & 1 ? &left : nullptr, own & 2 ? &right : nullptr };
        const std::vector<NozzleToolSource>           rack{ { "T2:0.6", own & 4 ? &coarse : nullptr } };
        for (const std::vector<int> &from : maps)
            for (const std::vector<int> &to : maps) {
                INFO("filled for " << from[0] << from[1] << from[2] << ", printed on " << to[0] << to[1] << to[2]);
                DynamicPrintConfig moved = machine(from), exact = machine(to);
                const bool         filled = fill_nozzle_process_slots(moved, sources, nullptr, &rack);
                CHECK(fill_nozzle_process_slots(exact, sources, nullptr, &rack) == filled);
                moved.option<ConfigOptionInts>("filament_map")->values = to;
                realign_nozzle_filament_values(moved);
                CHECK(moved.diff(exact) == t_config_option_keys());
                if (own == 7 && c.pin == 0.6 && to[2] == 2)
                    CHECK(outer_wall_speed_of(moved, 2) == Approx(70.));
                if (own == 7 && to[0] == 2)
                    CHECK(outer_wall_speed_of(moved, 0) == Approx(80.));
            }
    }
}

TEST_CASE("A filament the plate moves to the 0.4 nozzle validates with the 0.4's widths", "[NozzleRackSlots][ChipScope][Validate]")
{
    // Filled for the global map (filament 3 on the right 0.8), sliced with the plate's (filament 3 on the left 0.4). Three
    // filaments on two nozzles: with as many nozzles as filaments the map is not read at all.
    DynamicPrintConfig filled = left04_right08(3, { 1, 2, 2 });
    filled.set_key_value("layer_change_gcode", new ConfigOptionString("G92 E0"));
    const DynamicPrintConfig right = right08_process(filled);
    REQUIRE(fill_nozzle_process_slots(filled, { nullptr, &right }));
    filled.option<ConfigOptionInts>("filament_map")->values = { 1, 2, 1 };

    auto validate_on_filament_3 = [](const DynamicPrintConfig &config, Print &print) {
        Model        model;
        ModelObject *object = model.add_object();
        object->name        = "cube";
        object->add_volume(make_cube(20., 20., 20.));
        object->add_instance();
        object->ensure_on_bed();
        for (const char *key : { "extruder", "wall_filament", "sparse_infill_filament", "solid_infill_filament" })
            object->config.set_key_value(key, new ConfigOptionInt(3));
        print.set_status_silent();
        print.apply(model, config);
        print.apply(model, config);
        return print.validate().string;
    };
    {
        Print             print;
        const std::string err = validate_on_filament_3(filled, print);
        INFO(err);
        CHECK(err.find("more than 2.0 x") == std::string::npos);
        CHECK(err.find("too wide") == std::string::npos);
        CHECK(widths_of(print.full_print_config(), "nozzle_inner_wall_line_width") == std::vector<double>{ 0.42, 0.82, 0.42 });
    }
    // Without the record (the values of an older fill) the widths stay where they were filled: the refusal the owner saw.
    {
        DynamicPrintConfig older = filled;
        older.set_key_value("nozzle_filament_tool", new ConfigOptionStrings());
        Print             print;
        const std::string err = validate_on_filament_3(older, print);
        INFO(err);
        CHECK(err.find("more than 2.0 x") != std::string::npos);
    }
}

TEST_CASE("H2C 0.4 with a 0.8 mounted and a 0.8/0.4/0.6 rack: each filament gets its own nozzle's process", "[NozzleRackSlots][ChipScope][PresetBundle]")
{
    // tests/h2c_mixedslice.3mf: left 0.4, right 0.8 (project size) with the rack 0.8,0.4,0.4,0.4,0.4,0.6, four filaments.
    PresetBundle &b = h2c_bundle({});
    b.set_num_filaments(4);
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 2, 2, 2 };
    REQUIRE(b.set_nozzle_diameter_override({ 0.4, 0.8 }));
    REQUIRE(b.set_rack_nozzle_override({ "", "0.8,0.4,0.4,0.4,0.4,0.6" }));
    REQUIRE(b.effective_nozzle_diameters().size() == 2);
    CHECK(b.effective_nozzle_diameters()[1] == Approx(0.8));
    // Tools: Left, Right (its mounted 0.8), Right 0.4, Right 0.6.
    REQUIRE(b.nozzle_tool_count() == 4);
    CHECK(b.nozzle_tool_ref(2).id == "T2:0.4");
    CHECK(b.nozzle_tool_ref(3).id == "T2:0.6");
    const PresetBundle::NozzleToolProcess right = b.nozzle_tool_process_info(1);
    REQUIRE(right.kind == PresetBundle::NozzleToolProcessKind::AutoPicked);
    CHECK(has(right.name, "0.8 nozzle"));
    const Preset *p08 = b.prints.find_preset(right.name, false);
    REQUIRE(p08 != nullptr);
    auto width_in = [](const DynamicPrintConfig &process, const char *key) {
        const auto *w = process.option<ConfigOptionFloatOrPercent>(key);
        return w != nullptr && w->value > 0. && !w->percent ? w->value : process.option<ConfigOptionFloatOrPercent>("line_width")->value;
    };
    const double w08   = width_in(p08->config, "inner_wall_line_width");
    const double plate = width_in(b.prints.get_edited_preset().config, "inner_wall_line_width");
    REQUIRE(w08 > 0.8);
    REQUIRE(plate < 0.8);

    SECTION("the plate's map decides which filaments the right nozzle's process reaches")
    {
        // The global map (the last sliced one): filament 4 on the right.
        const DynamicPrintConfig global = b.full_config();
        CHECK(widths_of(global, "nozzle_inner_wall_line_width") == std::vector<double>{ plate, w08, w08, w08 });
        // The plate's map (2,2,2,1): filament 4 on the left 0.4 gets the plate's widths, filament 1 the 0.8's.
        const DynamicPrintConfig exact = b.full_config_for_filament_map({ 2, 2, 2, 1 });
        CHECK(widths_of(exact, "nozzle_inner_wall_line_width") == std::vector<double>{ w08, w08, w08, plate });
        CHECK(strings_of(exact, "nozzle_filament_tool") == std::vector<std::string>{ "T2", "T2", "T2", "T1" });
        // Print::apply's realignment of the global fill gives exactly the same values.
        DynamicPrintConfig realigned = global;
        realigned.option<ConfigOptionInts>("filament_map")->values = { 2, 2, 2, 1 };
        REQUIRE(realign_nozzle_filament_values(realigned));
        for (const auto &entry : nozzle_line_width_keys())
            CHECK(widths_of(realigned, entry.first.c_str()) == widths_of(exact, entry.first.c_str()));
        CHECK(strings_of(realigned, "nozzle_region_values") == strings_of(exact, "nozzle_region_values"));
        // An empty map is the plain full config.
        CHECK(b.full_config_for_filament_map({}).diff(global).empty());
    }
    SECTION("pinned to rack sizes, each filament prints with the process of its slot's size (chip scope per slot)")
    {
        // Filament 2 on the right's 0.4 slots, filament 3 on its 0.6. The plate's map is set by hand: on an automatic map a 0.4 pin,
        // which both extruders can take, is read on the left (rack pin rule R2) until the grouping has run.
        b.project_config.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(FilamentMapMode::fmmManual));
        b.project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true)->values = { 0., 0.4, 0.6, 0. };
        const PresetBundle::NozzleToolProcess r06 = b.nozzle_tool_process_info(3);
        REQUIRE(r06.kind == PresetBundle::NozzleToolProcessKind::AutoPicked);
        const Preset *p06 = b.prints.find_preset(r06.name, false);
        REQUIRE(p06 != nullptr);
        const double w06 = width_in(p06->config, "inner_wall_line_width");
        CHECK(b.nozzle_tool_process_info(2).kind == PresetBundle::NozzleToolProcessKind::FollowsPlate);

        const DynamicPrintConfig exact = b.full_config_for_filament_map({ 2, 2, 2, 1 });
        CHECK(strings_of(exact, "nozzle_filament_tool") == std::vector<std::string>{ "T2", "T2:0.4", "T2:0.6", "T1" });
        CHECK(widths_of(exact, "nozzle_inner_wall_line_width") == std::vector<double>{ w08, plate, w06, plate });
        const std::vector<std::string> regions = strings_of(exact, "nozzle_region_values");
        REQUIRE(regions.size() == 4);
        CHECK(regions[1] == regions[3]); // both on a 0.4: the plate's
        CHECK(regions[0] != regions[1]);

        // Showing a tool on the Process tab (a chip click) changes neither the scope nor marks anything changed.
        REQUIRE(b.begin_nozzle_tool_view(1));
        CHECK(widths_of(b.full_config_for_filament_map({ 2, 2, 2, 1 }), "nozzle_inner_wall_line_width") ==
              std::vector<double>{ w08, plate, w06, plate });
        CHECK_FALSE(b.nozzle_tool_process_info(1).edited);
        b.end_nozzle_tool_view();
        REQUIRE(b.begin_nozzle_tool_view(0));
        CHECK_FALSE(b.nozzle_tool_process_info(0).edited);
        b.end_nozzle_tool_view();
        CHECK(b.nozzle_process_edits_map().empty());
        for (size_t tool = 0; tool < 4; ++tool)
            CHECK_FALSE(b.nozzle_tool_process_info(tool).edited);
        CHECK(widths_of(b.full_config_for_filament_map({ 2, 2, 2, 1 }), "nozzle_inner_wall_line_width") ==
              std::vector<double>{ w08, plate, w06, plate });

        // Moving filament 4 to the right (its pin; the plate's map follows): it prints with the mounted 0.8's process.
        const DynamicPrintConfig moved = b.full_config_for_filament_map({ 2, 2, 2, 2 });
        CHECK(widths_of(moved, "nozzle_inner_wall_line_width") == std::vector<double>{ w08, plate, w06, w08 });
        b.project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter")->values = { 0. };
    }
    b.set_rack_nozzle_override({});
    b.set_nozzle_diameter_override({ 0. });
    b.project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true)->values = { 0. };
    b.set_num_filaments(3);
}

TEST_CASE("A nozzle chip is an override layered over the Plate", "[NozzleRackSlots][ChipScope][PlateLayer]")
{
    // Owner model 2026-11-04: Plate is the base layer, fully editable; a chip's changes replace the plate's value for that
    // nozzle only. A tool that follows the plate prints the plate's process with its own changes on top.
    DynamicPrintConfig plate = left04_right08(3, { 1, 2, 2 });
    plate.set_key_value("sparse_infill_density", new ConfigOptionPercent(15));
    DynamicPrintConfig own;
    own.set_key_value("wall_loops", new ConfigOptionInt(4));
    DynamicPrintConfig tool = nozzle_tool_process(plate, plate, &own);
    CHECK(tool.opt_int("wall_loops") == 4);
    CHECK(tool.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(15));
    // A Plate edit of a setting the chip did not change reaches the chip; the chip's own change stays.
    plate.set_key_value("sparse_infill_density", new ConfigOptionPercent(30));
    plate.set_key_value("wall_loops", new ConfigOptionInt(3));
    tool = nozzle_tool_process(plate, plate, &own);
    CHECK(tool.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(30));
    CHECK(tool.opt_int("wall_loops") == 4);
    // Without changes (the reset path) the chip is the plate again.
    CHECK(nozzle_tool_process(plate, plate, nullptr).opt_int("wall_loops") == 3);
    // Region settings are both: editable on Plate and overridable per chip.
    CHECK(is_per_tool_process_option("wall_loops"));
    CHECK(is_per_tool_process_option("sparse_infill_density"));
}

// ---- H3C (owner report 2026-11-06): one extruder, a nine-slot rack of mixed sizes ----------------------------------------

TEST_CASE("A single extruder with a nozzle rack takes a process per size; one size is one tool", "[NozzleProcess][NozzleRackSlots][H3C]")
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(2);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = true;
    cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 9 }));
    // Owner report 2026-11-14: the default rack (nine of the mounted size) is a per-nozzle printer too: one tool, T1.
    CHECK(single_extruder_nozzle_rack(cfg));
    CHECK(supports_nozzle_processes(cfg));
    CHECK(nozzle_tool_entries(cfg).size() == 1);
    CHECK(nozzle_slot_tools(cfg).empty());
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.4,0.4" };
    CHECK(supports_nozzle_processes(cfg));
    CHECK(nozzle_tool_entries(cfg).size() == 1);
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.6,0.8,0.4" };
    CHECK(supports_nozzle_processes(cfg));
    CHECK_FALSE(supports_filament_nozzle_assignment(cfg));
    const std::vector<NozzleToolEntry> entries = nozzle_tool_entries(cfg);
    REQUIRE(entries.size() == 3);
    CHECK(nozzle_tool_entry_id(entries[0]) == "T1");
    CHECK(nozzle_tool_entry_id(entries[1]) == "T1:0.6");
    CHECK(nozzle_tool_entry_id(entries[2]) == "T1:0.8");
    // No rack (a printer with one nozzle and an AMS): nothing changes.
    cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 1 }));
    CHECK_FALSE(single_extruder_nozzle_rack(cfg));
    CHECK_FALSE(supports_nozzle_processes(cfg));
    // A config that declares no rack count (custom printers, older tests) is no rack printer either.
    cfg.erase("extruder_max_nozzle_count");
    CHECK_FALSE(single_extruder_nozzle_rack(cfg));
    CHECK_FALSE(supports_nozzle_processes(cfg));
}

TEST_CASE("single_extruder_nozzle_rack is the H3C class only: not the H2C, U1 or a single-nozzle printer", "[NozzleProcess][NozzleRackSlots][H3C]")
{
    DynamicPrintConfig h2c = DynamicPrintConfig::full_print_config();
    h2c.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "extruder_max_nozzle_count", "1,6" }, { "single_extruder_multi_material", "0" } });
    CHECK_FALSE(single_extruder_nozzle_rack(h2c));
    CHECK(supports_nozzle_processes(h2c)); // as before: two extruders
    DynamicPrintConfig u1 = DynamicPrintConfig::full_print_config();
    u1.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4,0.4,0.4" }, { "extruder_max_nozzle_count", "1,1,1,1" }, { "single_extruder_multi_material", "0" } });
    CHECK_FALSE(single_extruder_nozzle_rack(u1));
    CHECK(supports_nozzle_processes(u1));
    DynamicPrintConfig x1c = DynamicPrintConfig::full_print_config();
    x1c.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "extruder_max_nozzle_count", "1" }, { "single_extruder_multi_material", "1" } });
    CHECK_FALSE(single_extruder_nozzle_rack(x1c));
    CHECK_FALSE(supports_nozzle_processes(x1c));
    DynamicPrintConfig h3c = DynamicPrintConfig::full_print_config();
    h3c.set_deserialize_strict({ { "nozzle_diameter", "0.4" }, { "extruder_max_nozzle_count", "9" }, { "single_extruder_multi_material", "1" } });
    CHECK(single_extruder_nozzle_rack(h3c));
    CHECK(supports_nozzle_processes(h3c));
    CHECK_FALSE(supports_filament_nozzle_assignment(h3c)); // the H3C keeps its rack pins
}

TEST_CASE("A chosen process's layer height in whole plate layers, held to the nozzle's window", "[NozzleProcess][H3C][LayerHeight]")
{
    // No chosen height: the size rule's band.
    CHECK(nozzle_process_band_size(0., 2, 0.2, 0.16, 0.56) == 2);
    // 0.4 on a 0.2 plate: 2; 0.3 on 0.1: 3; 0.24 on 0.2: 1 (every layer).
    CHECK(nozzle_process_band_size(0.4, 2, 0.2, 0.16, 0.56) == 2);
    CHECK(nozzle_process_band_size(0.3, 2, 0.1, 0.16, 0.56) == 3);
    CHECK(nozzle_process_band_size(0.24, 2, 0.2, 0.16, 0.56) == 1);
    // Above the window: held to it (0.8 on 0.2 -> 0.4); a band that rounds below the window's floor grows into it.
    CHECK(nozzle_process_band_size(0.8, 2, 0.2, 0.16, 0.56) == 2);
    CHECK(nozzle_process_band_size(0.15, 2, 0.05, 0.16, 0.56) == 4);

    DynamicPrintConfig plate = DynamicPrintConfig::full_print_config();
    plate.set_key_value("layer_height", new ConfigOptionFloat(0.2));
    DynamicPrintConfig chosen = plate;
    chosen.set_key_value("layer_height", new ConfigOptionFloat(0.4));
    DynamicPrintConfig tool = nozzle_tool_process(plate, chosen, nullptr);
    CHECK(tool.opt_float("layer_height") == Approx(0.2)); // the plate's grid, as before
    set_nozzle_tool_layer_height(tool, chosen);
    REQUIRE(tool.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height") != nullptr);
    REQUIRE(tool.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height")->values.size() == 1);
    CHECK(tool.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height")->values[0].value == Approx(0.4));
    // It makes the tool differ from the plate even when nothing else does.
    CHECK(nozzle_process_diff(tool, plate).has("nozzle_layer_height"));
    set_nozzle_tool_layer_height(tool, plate);
    CHECK_FALSE(tool.has("nozzle_layer_height"));
    CHECK(nozzle_process_diff(tool, plate).empty());
}

namespace {

PresetBundle &h3c_bundle(const std::vector<std::string> &rack_override)
{
    PresetBundle &b = bbl_bundle();
    b.end_nozzle_tool_view();
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H3C", true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    if (b.filament_presets.size() != 3)
        b.set_num_filaments(3);
    b.project_config.option<ConfigOptionInts>("filament_map", true)->values = { 1, 1, 1 };
    b.project_config.option<ConfigOptionStrings>("nozzle_process_presets", true)->values.clear();
    b.project_config.option<ConfigOptionStrings>("nozzle_process_edits", true)->values.clear();
    b.project_config.option<ConfigOptionStrings>("nozzle_slot_process_presets", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0 };
    b.set_nozzle_diameter_override({ 0. });
    b.set_rack_nozzle_override(rack_override);
    return b;
}

} // namespace

TEST_CASE("H3C: the rack's 0.6 and 0.8 are tools with their own process; a chosen one sets the 0.8's layer height", "[NozzleProcess][NozzleRackSlots][H3C][PresetBundle]")
{
    using Kind = PresetBundle::NozzleToolProcessKind;
    SECTION("the stock rack (nine 0.4): T1 and the TPU285 slot follow the plate, nothing reaches the slicing config")
    {
        PresetBundle &b = h3c_bundle({});
        CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1 }); // slot 8 (TPU285) is a tool of its own
        // Owner report 2026-11-14: the per-nozzle process system is on for the H3C whatever its rack holds.
        CHECK(supports_nozzle_processes(b.printer_config_with_project_sizes()));
        CHECK(b.nozzle_tool_count() == 2);
        CHECK(b.nozzle_tool_ref(0).id == "T1");
        CHECK(b.nozzle_tool_process_info(0).kind == Kind::FollowsPlate);
        CHECK_FALSE(b.nozzle_process_choices_set());
        const DynamicPrintConfig full = b.full_config();
        CHECK(full.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height")->values.empty());
        CHECK(full.option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
        CHECK(full.option<ConfigOptionInts>("nozzle_process_missing")->values.empty());
        CHECK(full.option<ConfigOptionStrings>("nozzle_region_values")->values.empty());
        CHECK(full.option<ConfigOptionFloatsOrPercents>("nozzle_line_width")->values.empty());
    }
    SECTION("the stock rack: a process chosen for T1 is what every filament prints with")
    {
        PresetBundle &b = h3c_bundle({});
        const double plate_outer = b.full_config().option<ConfigOptionFloats>("outer_wall_speed")->get_at(0);
        REQUIRE(b.set_nozzle_process(0, "0.12mm High Quality @BBL H3C"));
        CHECK(b.nozzle_tool_process_info(0).kind == Kind::Chosen);
        CHECK(b.nozzle_process_choices_set());
        const Preset *fine = b.prints.find_preset("0.12mm High Quality @BBL H3C", false);
        REQUIRE(fine != nullptr);
        const double fine_outer = fine->config.option<ConfigOptionFloats>("outer_wall_speed")->get_at(0);
        const DynamicPrintConfig full = b.full_config();
        CHECK(full.opt_float("layer_height") == Approx(0.2)); // the plate's grid stays
        // Every filament (all on the one extruder) reads T1's speeds.
        REQUIRE(std::abs(fine_outer - plate_outer) > 1.);
        CHECK(std::stod(nozzle_process_value(full, "outer_wall_speed", 0, false)) == Approx(fine_outer));
        b.set_nozzle_process(0, "");
        CHECK(b.nozzle_tool_process_info(0).kind == Kind::FollowsPlate);
        CHECK(b.full_config().option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
    }
    SECTION("rack 0.4 / 0.6 / 0.8: T1, T1 0.6, T1 0.8, each size picked its system process; the badges stay rack pins")
    {
        PresetBundle &b = h3c_bundle({ "0.4,0.4,0.6,0.8" });
        CHECK(supports_nozzle_processes(b.printer_config_with_project_sizes()));
        CHECK_FALSE(b.filament_nozzle_assignment_supported());
        CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1, 2 });
        CHECK(b.nozzle_tool_ref(1).id == "T1:0.6");
        CHECK(b.nozzle_tool_ref(2).id == "T1:0.8");
        CHECK(b.nozzle_tool_process_info(0).kind == Kind::FollowsPlate);
        const PresetBundle::NozzleToolProcess p06 = b.nozzle_tool_process_info(1);
        const PresetBundle::NozzleToolProcess p08 = b.nozzle_tool_process_info(2);
        CHECK(p06.kind == Kind::AutoPicked);
        CHECK(has(p06.name, "H3C 0.6 nozzle"));
        CHECK(p08.kind == Kind::AutoPicked);
        CHECK(has(p08.name, "H3C 0.8 nozzle"));

        // Filament 2 on slot 3 (0.6), filament 3 on slot 4 (0.8): each prints its size's process.
        REQUIRE(b.set_filament_rack_slot(1, 3));
        REQUIRE(b.set_filament_rack_slot(2, 4));
        DynamicPrintConfig full = b.full_config();
        CHECK(nozzle_diameter_for_filament(full, 2) == Approx(0.6));
        CHECK(nozzle_diameter_for_filament(full, 3) == Approx(0.8));
        const auto *slots = full.option<ConfigOptionInts>("nozzle_filament_process_slot");
        REQUIRE(slots->values.size() == 3);
        CHECK(slots->values[0] == -1);
        CHECK(slots->values[1] >= 0);
        CHECK(slots->values[2] >= 0);
        CHECK(slots->values[1] != slots->values[2]);
        // Picked processes leave the slab height to the size rule.
        CHECK(full.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height")->values.empty());
        CHECK(full.option<ConfigOptionInts>("nozzle_process_missing")->values.empty());
        CHECK(full.option<ConfigOptionStrings>("nozzle_slot_process_missing")->values.empty());

        // The owner's hand test: choose the 0.40 mm process for the 0.8 nozzle.
        REQUIRE(b.set_nozzle_process(2, "0.40mm Standard @BBL H3C 0.8 nozzle"));
        CHECK(b.nozzle_tool_process_info(2).kind == Kind::Chosen);
        full = b.full_config();
        CHECK(full.opt_float("layer_height") == Approx(0.2)); // the plate's grid
        const auto *heights = full.option<ConfigOptionFloatsOrPercents>("nozzle_layer_height");
        REQUIRE(heights->values.size() == 3);
        CHECK(heights->values[0].value == 0.);
        CHECK(heights->values[1].value == 0.);
        CHECK(heights->values[2].value == Approx(0.4));
        // The same while that tool is shown on the Process tab.
        REQUIRE(b.begin_nozzle_tool_view(2));
        CHECK(b.prints.get_selected_preset_name() == "0.40mm Standard @BBL H3C 0.8 nozzle");
        full = b.full_config();
        CHECK(nozzle_layer_height_for_filament(full, 3) == Approx(0.4));
        b.end_nozzle_tool_view();

        b.set_nozzle_process(2, "");
        b.set_filament_rack_slot(1, 0);
        b.set_filament_rack_slot(2, 0);
        b.set_rack_nozzle_override({});
    }
}

// ---- H3C slot process groups (owner 2026-11-14): pinned slots and the TPU285 slot are tools of their own -----------------------

namespace {

// An H3C-like single extruder: nine 0.4 slots, slot 8 TPU285; three filaments, the third 2.85 mm.
DynamicPrintConfig h3c_slots_config(const std::vector<int> &pins)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(3);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4 };
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = true;
    cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable({ 9 }));
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.4,0.4,0.4,0.4,0.4,0.4,0.4:tpu285,0.4" };
    cfg.option<ConfigOptionFloats>("filament_diameter", true)->values              = { 1.75, 1.75, 2.85 };
    cfg.option<ConfigOptionInts>("filament_map", true)->values                     = { 1, 1, 1 };
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values        = pins;
    return cfg;
}

std::vector<std::string> entry_ids(const ConfigBase &cfg)
{
    std::vector<std::string> out;
    for (const NozzleToolEntry &entry : nozzle_tool_entries(cfg))
        out.push_back(nozzle_tool_entry_id(entry));
    return out;
}

} // namespace

TEST_CASE("H3C slot tool ids: T1.9 parses, size ids and extruder ids do not", "[NozzleProcess][NozzleRackSlots][H3C][SlotGroups]")
{
    CHECK(nozzle_rack_slot_tool_id(0, 9) == "T1.9");
    size_t e = 7;
    int    k = 0;
    REQUIRE(parse_nozzle_rack_slot_tool_id("T1.9", e, k));
    CHECK(e == 0);
    CHECK(k == 9);
    CHECK_FALSE(parse_nozzle_rack_slot_tool_id("T1:0.6", e, k));
    CHECK_FALSE(parse_nozzle_rack_slot_tool_id("T1", e, k));
    CHECK_FALSE(parse_nozzle_rack_slot_tool_id("T1.x", e, k));
    CHECK_FALSE(parse_nozzle_rack_slot_tool_id("T1.0", e, k));
    CHECK(nozzle_tool_id_extruder("T1.9") == -1);
    CHECK(is_nozzle_rack_tool_id("T1.9"));
    CHECK(is_nozzle_rack_tool_id("T2:0.6"));
    CHECK_FALSE(is_nozzle_rack_tool_id("T2"));
    // Stored choices keep slot ids next to size ids.
    DynamicPrintConfig cfg;
    cfg.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings({ "T1.9\nA", "T1:0.6\nB", "bad\nC" }));
    const std::map<std::string, std::string> names = nozzle_slot_process_names(cfg);
    CHECK(names.size() == 2);
    CHECK(names.at("T1.9") == "A");
    CHECK(names.at("T1:0.6") == "B");
}

TEST_CASE("H3C: the TPU285 slot and every pinned slot are tools of their own; the rest stays in the size group", "[NozzleProcess][NozzleRackSlots][H3C][SlotGroups]")
{
    SECTION("nothing pinned: T1 (slots 1-7, 9) and the TPU285 slot 8")
    {
        const DynamicPrintConfig cfg = h3c_slots_config({ 0 });
        CHECK(split_rack_slots(cfg, 0) == std::vector<int>{ 8 });
        CHECK(entry_ids(cfg) == std::vector<std::string>{ "T1", "T1.8" });
        CHECK(nozzle_filament_group_id(cfg, 1).empty());
        CHECK(nozzle_filament_group_id(cfg, 2).empty());
        CHECK(nozzle_filament_group_id(cfg, 3) == "T1.8"); // 2.85 mm: the TPU285 nozzle
        CHECK(nozzle_filament_tool_name(cfg, 3) == "T1 slot 8");
        CHECK(nozzle_filament_tool_id(cfg, 1) == "T1");
    }
    SECTION("filament 2 (PETG) pinned to slot 9: T1 covers 1-7, slot 9 is its own tool")
    {
        const DynamicPrintConfig cfg = h3c_slots_config({ 0, 9, 0 });
        CHECK(split_rack_slots(cfg, 0) == std::vector<int>{ 8, 9 });
        CHECK(entry_ids(cfg) == std::vector<std::string>{ "T1", "T1.8", "T1.9" });
        const std::vector<NozzleToolEntry> slots = nozzle_slot_tools(cfg);
        REQUIRE(slots.size() == 2);
        CHECK(slots[1].rack_slot == 9);
        CHECK(slots[1].diameter == Approx(0.4));
        CHECK(nozzle_tool_entry_name(cfg, slots[1]) == "T1 slot 9");
        CHECK(nozzle_filament_group_id(cfg, 1).empty());
        CHECK(nozzle_filament_group_id(cfg, 2) == "T1.9");
        CHECK(nozzle_filament_group_id(cfg, 3) == "T1.8");
        CHECK(filament_split_rack_slot(cfg, 2) == 9);
    }
    SECTION("two filaments pinned to one slot share its tool; a pin on the TPU285 slot is that slot's tool")
    {
        const DynamicPrintConfig cfg = h3c_slots_config({ 9, 9, 8 });
        CHECK(entry_ids(cfg) == std::vector<std::string>{ "T1", "T1.8", "T1.9" });
        CHECK(nozzle_filament_group_id(cfg, 1) == "T1.9");
        CHECK(nozzle_filament_group_id(cfg, 2) == "T1.9");
        CHECK(nozzle_filament_group_id(cfg, 3) == "T1.8");
    }
    SECTION("a mixed rack: a pinned 0.6 slot splits off, a size held only by pinned slots has no size group")
    {
        DynamicPrintConfig cfg = h3c_slots_config({ 0, 4, 0 });
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "0.4,0.4,0.6,0.6" };
        CHECK(entry_ids(cfg) == std::vector<std::string>{ "T1", "T1:0.6", "T1.4" });
        CHECK(nozzle_filament_group_id(cfg, 2) == "T1.4");
        cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 3, 4, 0 };
        CHECK(entry_ids(cfg) == std::vector<std::string>{ "T1", "T1.3", "T1.4" });
        CHECK(nozzle_filament_group_id(cfg, 1) == "T1.3");
    }
}

TEST_CASE("H2C and U1 keep their tools: no slot tools from pins or nozzle types", "[NozzleProcess][NozzleRackSlots][SlotGroups]")
{
    DynamicPrintConfig h2c = DynamicPrintConfig::full_print_config();
    h2c.set_num_filaments(2);
    h2c.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" },
                                 { "extruder_max_nozzle_count", "1,6" },
                                 { "single_extruder_multi_material", "0" },
                                 { "filament_map", "2,2" },
                                 { "filament_rack_nozzle_slot", "3,6" } });
    h2c.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "", "0.4,0.4,0.6:high_flow,0.4,0.4,0.6" };
    CHECK(split_rack_slots(h2c, 0).empty());
    CHECK(split_rack_slots(h2c, 1).empty());
    CHECK(entry_ids(h2c) == std::vector<std::string>{ "T1", "T2", "T2:0.6" });
    CHECK(nozzle_slot_tools(h2c).size() == 1);
    CHECK(nozzle_slot_tools(h2c)[0].rack_slot == 0);

    DynamicPrintConfig u1 = DynamicPrintConfig::full_print_config();
    u1.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4,0.4,0.4" }, { "extruder_max_nozzle_count", "1,1,1,1" }, { "single_extruder_multi_material", "0" } });
    CHECK(entry_ids(u1) == std::vector<std::string>{ "T1", "T2", "T3", "T4" });
}

TEST_CASE("H3C chips: a slot tool shows its tile, the size group the tiles not split off", "[NozzleStrip][H3C][SlotGroups]")
{
    const DynamicPrintConfig           cfg   = h3c_slots_config({ 0, 9, 0 });
    const NozzleStripInput             in    = nozzle_strip_input(cfg, false);
    const std::vector<NozzleStripTile> tiles = nozzle_strip_tiles(in);
    const std::vector<int>             split = split_rack_slots(cfg, 0);
    const NozzleChip                   base  = nozzle_chip_for(tiles, 0, 0.4, 0, split);
    CHECK(base.tiles == "1-7");
    CHECK(base.flow == "Std");
    const NozzleChip tpu = nozzle_chip_for(tiles, 0, 0.4, 8, split);
    CHECK(tpu.tiles == "8");
    CHECK(tpu.flow == "TPU285");
    CHECK(nozzle_chip_for(tiles, 0, 0.4, 9, split).tiles == "9");
    // The old call: every tile of the size.
    CHECK(nozzle_chip_for(tiles, 0, 0.4).tiles == "1-9");
}

TEST_CASE("H3C preset bundle: pinning a filament to a slot gives that slot a process of its own", "[NozzleProcess][NozzleRackSlots][H3C][PresetBundle][SlotGroups]")
{
    using Kind      = PresetBundle::NozzleToolProcessKind;
    PresetBundle &b = h3c_bundle({});
    // The stock rack: T1 and the TPU285 slot 8, both following the plate; nothing reaches the slicing config.
    CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1 });
    CHECK(b.nozzle_tool_ref(1).id == "T1.8");
    CHECK(b.nozzle_tool_ref(1).rack_slot == 8);
    CHECK(b.nozzle_tool_name(1) == "T1 slot 8");
    CHECK(b.nozzle_tool_process_info(1).kind == Kind::FollowsPlate);
    CHECK(b.nozzle_split_rack_slots(0) == std::vector<int>{ 8 });
    {
        const DynamicPrintConfig full = b.full_config();
        CHECK(full.option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
        CHECK(full.option<ConfigOptionStrings>("nozzle_slot_process_missing")->values.empty());
    }

    // Filament 2 on slot 9 with its own process: filament 1 keeps the plate's, filament 2 reads slot 9's.
    REQUIRE(b.set_filament_rack_slot(1, 9));
    CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1, 2 });
    CHECK(b.nozzle_tool_ref(2).id == "T1.9");
    CHECK(b.nozzle_tool_index("T1.9") == 2);
    REQUIRE(b.set_nozzle_process(2, "0.12mm High Quality @BBL H3C"));
    CHECK(b.nozzle_tool_process_info(2).kind == Kind::Chosen);
    CHECK(b.nozzle_tool_selection(2) == "0.12mm High Quality @BBL H3C");
    DynamicPrintConfig full = b.full_config();
    const auto *slots = full.option<ConfigOptionInts>("nozzle_filament_process_slot");
    REQUIRE(slots->values.size() == 3);
    CHECK(slots->values[0] == -1);
    REQUIRE(slots->values[1] >= 0);
    CHECK(slots->values[2] == -1);
    const auto *speed = full.option<ConfigOptionFloats>("outer_wall_speed");
    REQUIRE(size_t(slots->values[1]) < speed->values.size());
    CHECK(speed->values[size_t(slots->values[1])] == Approx(60.));
    CHECK(speed->values[0] == Approx(200.));
    const auto *tools = full.option<ConfigOptionStrings>("nozzle_filament_tool");
    REQUIRE(tools->values.size() == 3);
    CHECK(tools->values[1] == "T1.9");

    // Unpinned: slot 9 goes back into T1 and its choice no longer applies.
    REQUIRE(b.set_filament_rack_slot(1, 0));
    CHECK(b.nozzle_selector_tools() == std::vector<size_t>{ 0, 1 });
    CHECK(b.nozzle_tool_index("T1.9") < 0);
    b.prune_nozzle_processes();
    CHECK(nozzle_slot_process_names(b.project_config).count("T1.9") == 0);
    CHECK(b.full_config().option<ConfigOptionInts>("nozzle_filament_process_slot")->values.empty());
}

// ---- A slot kept for another printer (owner report 2026-12-30) ----------------------------------------------------------------
// Filament 1 on rack slot 2 of an H2C, then an H2D selected: the slice stopped with "set to print on Right slot 2, but that rack
// has 0 nozzles". On a printer without a rack the slot has no effect and is only remembered.

namespace {

// `counts`: the nozzles each extruder can hold; filament 2 has slot 2.
DynamicPrintConfig config_with_slot(const std::vector<int> &counts, const std::string &map_mode)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_num_filaments(3);
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = std::vector<double>(counts.size(), 0.4);
    cfg.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = counts.size() == 1;
    cfg.option<ConfigOptionInts>("filament_map", true)->values                  = counts.size() == 2 ? std::vector<int>{ 1, 2, 2 } : std::vector<int>{ 1, 1, 1 };
    cfg.set_deserialize_strict({ { "filament_map_mode", map_mode } });
    cfg.set_key_value("extruder_max_nozzle_count", new ConfigOptionIntsNullable(counts));
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot", true)->values = { 0, 2, 0 };
    return cfg;
}

std::string rack_error(const DynamicPrintConfig &cfg)
{
    PrintConfig print_config;
    print_config.apply(cfg, true);
    return validate_rack_nozzle_diameters(print_config, { 0, 1, 2 });
}

} // namespace

TEST_CASE("A saved rack slot has no effect on a printer without a rack", "[NozzleRackSlots][Pins][OtherPrinter]")
{
    const std::string mode = GENERATE(as<std::string>{}, "Auto For Flush", "Manual");
    // H2D, X1C, U1.
    const std::vector<int> counts = GENERATE(std::vector<int>{ 1, 1 }, std::vector<int>{ 1 }, std::vector<int>{ 1, 1, 1, 1 });
    CAPTURE(mode, counts.size());
    const DynamicPrintConfig cfg = config_with_slot(counts, mode);
    CHECK_FALSE(printer_has_nozzle_rack(cfg));
    CHECK(saved_filament_rack_slot(cfg, 2) == 2);
    CHECK(has_saved_filament_rack_slots(cfg));
    CHECK(filament_rack_slot_in_effect(cfg, 2) == 0);
    CHECK_FALSE(has_filament_rack_slots_in_effect(cfg));
    CHECK(rack_error(cfg).empty());
    CHECK(rack_slots_in_use(cfg, { 0, 1, 2 }).empty()); // what the send checks read
    CHECK_FALSE(has_used_rack_pins(cfg, { 0, 1, 2 }));

    // As a project that never had a slot.
    DynamicPrintConfig none = cfg;
    none.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0 };
    CHECK(rack_pin_extruders(cfg, 2) == rack_pin_extruders(none, 2));
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(cfg), 2) == nozzle_diameter_for_filament(static_cast<const ConfigBase &>(none), 2));
    CHECK(entry_ids(cfg) == entry_ids(none));
    PrintConfig print_config;
    print_config.apply(cfg, true);
    std::vector<int> grouped{ 0, 1, 1 };
    CHECK(pin_rack_nozzle_diameters(print_config, { nozzle(0, 0, "0.4"), nozzle(1, 1, "0.4") }, { 0, 1, 2 }, grouped) == 0);
    CHECK(grouped == std::vector<int>{ 0, 1, 1 });
}

TEST_CASE("On a printer with a rack a slot that is not there still refuses the slice", "[NozzleRackSlots][Pins][OtherPrinter]")
{
    DynamicPrintConfig cfg = config_with_slot({ 1, 6 }, "Manual");
    CHECK(filament_rack_slot_in_effect(cfg, 2) == 2);
    CHECK(rack_error(cfg).empty()); // the machine's own rack of six
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4" };
    CHECK(has(rack_error(cfg), "slot 2"));
    CHECK(has(rack_error(cfg), "has 1 nozzles"));
    // A Hybrid extruder without rack sizes: the rack is not set up, the slot is not dropped in silence.
    cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "", "" };
    cfg.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values = { int(nvtStandard), int(nvtHybrid) };
    CHECK(filament_rack_slot_in_effect(cfg, 2) == 2);
    CHECK(has(rack_error(cfg), "has 0 nozzles"));
    // The H3C: one extruder with a rack.
    const DynamicPrintConfig h3c = config_with_slot({ 9 }, "Auto For Flush");
    CHECK(filament_rack_slot_in_effect(h3c, 2) == 2);
    CHECK(rack_error(h3c).empty());
    // A config that does not say how many nozzles an extruder holds: its rack text does.
    DynamicPrintConfig plain;
    plain.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4" }, { "filament_rack_nozzle_slot", "0,2" } });
    CHECK(filament_rack_slot_in_effect(plain, 2) == 0);
    plain.set_key_value("extruder_rack_nozzle_diameter", new ConfigOptionStrings({ "", "0.4,0.4" }));
    CHECK(filament_rack_slot_in_effect(plain, 2) == 2);
}

TEST_CASE("A rack slot is remembered from the H2C over the H2D and back, also through a saved project", "[NozzleRackSlots][Pins][OtherPrinter][PresetBundle]")
{
    PresetBundle &b = h2c_bundle({});
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values = { 0, 2, 0 };
    b.note_filament_routing_layout();
    b.set_filament_rack_slot(1, 2);
    REQUIRE(b.filament_rack_slot_choice(1) == 2);

    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    CHECK_FALSE(b.update_filament_routing_for_printer());
    CHECK(b.filament_rack_slot_choice(1) == 0); // what the badge and the menu show
    const DynamicPrintConfig full = b.full_config();
    CHECK(filament_rack_slot_in_effect(full, 2) == 0);
    CHECK(saved_filament_rack_slot(full, 2) == 2); // what the project file gets
    CHECK(rack_error(full).empty());
    CHECK(b.project_config.option<ConfigOptionInts>("filament_side_pin")->values == std::vector<int>{ 0, 2, 0 }); // still on the right

    SECTION("back on the H2C")
    {
        REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
        CHECK_FALSE(b.update_filament_routing_for_printer());
        CHECK(b.filament_rack_slot_choice(1) == 2);
    }
    SECTION("saved and opened on the H2D, then back on the H2C")
    {
        const std::vector<std::string> filaments = b.filament_presets;
        b.project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values = { 0 }; // the open project knows no slot
        b.load_config_model("rack_slot.3mf", full);
        CHECK(b.printers.get_edited_preset().name == "Bambu Lab H2D 0.4 nozzle");
        CHECK(b.filament_rack_slot_choice(1) == 0);
        REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
        b.update_filament_routing_for_printer();
        CHECK(b.filament_rack_slot_choice(1) == 2);
        b.filament_presets = filaments;
    }
    b.set_filament_rack_slot(1, 0);
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values = { 0 };
}

TEST_CASE("A filament put on the left of a printer without a rack gives its remembered slot up", "[NozzleRackSlots][Pins][OtherPrinter]")
{
    // Filaments 1 and 3 have a slot.
    const std::vector<int> saved{ 2, 0, 5 };
    CHECK(rack_choices_given_up(saved, { { { 2, 1, 2 }, { 0, 1, 2 } } }).empty());
    CHECK(rack_choices_given_up(saved, { { { 1, 1, 2 }, { 0, 1, 2 } } }) == std::vector<unsigned int>{ 0 });
    // A filament the plate does not use keeps it: its place in the map says nothing.
    CHECK(rack_choices_given_up(saved, { { { 1, 1, 1 }, { 1, 2 } } }) == std::vector<unsigned int>{ 2 });
    // Another plate has it on the right.
    CHECK(rack_choices_given_up(saved, { { { 1, 1, 2 }, { 0 } }, { { 2, 1, 2 }, { 0 } } }).empty());
    // An automatic plate has no map.
    CHECK(rack_choices_given_up(saved, { { {}, { 0, 1, 2 } } }).empty());
    // What the project keeps: a slot or a size.
    DynamicPrintConfig project;
    CHECK(saved_filament_rack_choices(project).empty());
    project.set_key_value("filament_rack_nozzle_slot", new ConfigOptionInts({ 0 }));
    project.set_key_value("filament_rack_nozzle_diameter", new ConfigOptionFloats({ 0., 0.6, 0. }));
    CHECK(saved_filament_rack_choices(project) == std::vector<int>{ 0, 1, 0 });
    project.set_key_value("filament_rack_nozzle_slot", new ConfigOptionInts({ 2, 0, 0, 5 }));
    CHECK(saved_filament_rack_choices(project) == std::vector<int>{ 1, 1, 0, 1 });
}

// ---- A size kept for another printer: "Right 0.6" of an H2C stopped the slice on an H2D ------------------------------------------

namespace {

// `counts`: the nozzles each extruder can hold; the first filament is pinned to `size` and filament 1 is on `side`.
DynamicPrintConfig config_with_size(const std::vector<int> &counts, const std::string &map_mode, double size, int side = 2)
{
    DynamicPrintConfig cfg = config_with_slot(counts, map_mode);
    cfg.option<ConfigOptionInts>("filament_rack_nozzle_slot")->values                = { 0 };
    cfg.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true)->values    = { size, 0., 0. };
    cfg.option<ConfigOptionStrings>("extruder_variant_list", true)->values           = std::vector<std::string>(counts.size(), "Direct Drive Standard,Direct Drive High Flow");
    if (counts.size() == 2)
        cfg.option<ConfigOptionInts>("filament_map")->values = { side, 1, 2 };
    return cfg;
}

} // namespace

TEST_CASE("A saved rack nozzle size has no effect on a printer without a rack", "[NozzleRackSlots][Pins][OtherPrinter]")
{
    const std::string      mode   = GENERATE(as<std::string>{}, "Auto For Flush", "Manual");
    const std::vector<int> counts = GENERATE(std::vector<int>{ 1, 1 }, std::vector<int>{ 1 }, std::vector<int>{ 1, 1, 1, 1 });
    // The project's rack text can be the H2C's too (a project sliced for another printer on the command line).
    const bool             rack_text = GENERATE(false, true);
    CAPTURE(mode, counts.size(), rack_text);
    DynamicPrintConfig cfg = config_with_size(counts, mode, 0.6);
    if (counts.size() == 2)
        REQUIRE(is_bambu_grouping_machine(cfg, 2)); // an H2D: where the slice was refused
    if (rack_text)
        cfg.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = std::vector<std::string>(counts.size(), "0.4,0.4,0.6");
    CHECK_FALSE(printer_takes_rack_sizes(cfg));
    CHECK(saved_filament_rack_size(cfg, 1) == Approx(0.6));
    CHECK(has_saved_filament_rack_sizes(cfg));
    CHECK(filament_rack_size_in_effect(cfg, 1) == 0.);
    CHECK(filament_rack_pin(cfg, 1) == 0.);
    CHECK(filament_rack_pin_choices(cfg, 1).empty());
    CHECK_FALSE(has_used_rack_pins(cfg, { 0, 1, 2 }));
    CHECK(rack_pin_extruders(cfg, 1).empty());
    CHECK_FALSE(tied_to_rack_nozzle(cfg, 0, 1));
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(cfg), 1) == Approx(0.4));
    PrintConfig print_config;
    print_config.apply(cfg, true);
    CHECK(nozzle_diameter_for_filament(print_config, 1) == Approx(0.4));
    CHECK(rack_error(cfg).empty());

    DynamicPrintConfig none = cfg;
    none.option<ConfigOptionFloats>("filament_rack_nozzle_diameter")->values = { 0. };
    CHECK(entry_ids(cfg) == entry_ids(none));
}

TEST_CASE("On a printer with a rack a saved rack nozzle size works and refuses as before", "[NozzleRackSlots][Pins][OtherPrinter]")
{
    // The left extruder of an H2C has no rack.
    DynamicPrintConfig left = config_with_size({ 1, 6 }, "Manual", 0.6, 1);
    REQUIRE(is_bambu_grouping_machine(left, 2));
    left.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4,0.4,0.6" };
    CHECK(filament_rack_size_in_effect(left, 1) == Approx(0.6));
    CHECK(rack_error(left) == "Filament 1 asks for a 0.6 mm rack nozzle, but the Left extruder has none.");
    // On the right it prints with the 0.6; a size the rack has not is refused.
    DynamicPrintConfig right = config_with_size({ 1, 6 }, "Manual", 0.6);
    right.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4,0.4,0.6" };
    CHECK(rack_error(right).empty());
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(right), 1) == Approx(0.6));
    CHECK(has_used_rack_pins(right, { 0 }));
    right.option<ConfigOptionStrings>("extruder_rack_nozzle_override")->values = { "", "0.4,0.4" };
    CHECK(rack_error(right) == "Filament 1 asks for a 0.6 mm rack nozzle, but extruder 2's rack has none.");
    // A printer preset that lists rack nozzles without the count takes sizes as well.
    DynamicPrintConfig listed = config_with_size({ 1, 1 }, "Manual", 0.6);
    listed.option<ConfigOptionStrings>("extruder_rack_nozzle_diameter", true)->values = { "", "0.4,0.6" };
    CHECK(printer_takes_rack_sizes(listed));
    CHECK(nozzle_diameter_for_filament(static_cast<const ConfigBase &>(listed), 1) == Approx(0.6));
}

TEST_CASE("A rack nozzle size chosen on the H2C does not stop the H2D, also through a saved project", "[NozzleRackSlots][Pins][OtherPrinter][PresetBundle]")
{
    PresetBundle &b = h2c_bundle({});
    b.project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values   = { "", "0.4,0.4,0.6" };
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values                  = { 0, 2, 0 };
    b.project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true)->values    = { 0., 0.6, 0. };
    b.note_filament_routing_layout();
    REQUIRE(b.filament_rack_size_choice(1) == Approx(0.6)); // the badge and the menu of the H2C
    CHECK(b.filament_rack_size_choice(0) == 0.);

    // The plate's map as the GUI hands it over: filament 2 on the right.
    const auto on_the_right = [](DynamicPrintConfig cfg) {
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2,1" } });
        return cfg;
    };
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL H2D", true));
    b.project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values.clear(); // each printer has its own rack
    CHECK_FALSE(b.update_filament_routing_for_printer());
    CHECK(b.filament_rack_size_choice(1) == 0.);
    const DynamicPrintConfig full = on_the_right(b.full_config());
    REQUIRE(is_bambu_grouping_machine(full, 2));
    CHECK(saved_filament_rack_size(full, 2) == Approx(0.6));
    CHECK(filament_rack_size_in_effect(full, 2) == 0.);
    CHECK(rack_error(full).empty());

    SECTION("back on the H2C")
    {
        REQUIRE(b.printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
        b.project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = { "", "0.4,0.4,0.6" };
        CHECK_FALSE(b.update_filament_routing_for_printer());
        CHECK(b.filament_rack_size_choice(1) == Approx(0.6));
        CHECK(rack_error(on_the_right(b.full_config())).empty());
    }
    SECTION("saved and opened on the H2D")
    {
        const std::vector<std::string> filaments = b.filament_presets;
        b.project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter")->values = { 0. }; // the open project knows no size
        b.load_config_model("rack_size.3mf", full);
        CHECK(b.printers.get_edited_preset().name == "Bambu Lab H2D 0.4 nozzle");
        CHECK(b.filament_rack_size_choice(1) == 0.);
        CHECK(rack_error(on_the_right(b.full_config())).empty());
        b.filament_presets = filaments;
    }
    CHECK(b.forget_filament_rack_choice(1));
    CHECK_FALSE(b.forget_filament_rack_choice(1));
    CHECK_FALSE(has_saved_filament_rack_sizes(b.project_config));
    b.project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values.clear();
    b.project_config.option<ConfigOptionInts>("filament_side_pin", true)->values = { 0 };
    b.project_config.set_deserialize_strict("filament_map_mode", "Auto For Flush");
}

TEST_CASE("Problems with the rack settings lead to the Extruder settings window", "[NozzleRackSlots][JumpTo]")
{
    for (const char *key : { "extruder_rack_nozzle_diameter", "extruder_rack_nozzle_override", "filament_rack_nozzle_diameter", "filament_rack_nozzle_slot" })
        CHECK(is_extruder_settings_key(key));
    CHECK_FALSE(is_extruder_settings_key("enable_prime_tower"));
    CHECK_FALSE(is_extruder_settings_key("nozzle_diameter"));
}
