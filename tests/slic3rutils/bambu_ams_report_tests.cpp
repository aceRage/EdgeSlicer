#include <catch2/catch.hpp>

// The wx / Windows headers first, as every GUI source has them (GUI_App.hpp): a libslic3r header
// read before them leaves std::byte and the SDK's byte ambiguous (see bambu_reprint_tests.cpp).
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/AmsDrying.hpp"
#include "slic3r/GUI/AmsDualLayout.hpp"
#include "slic3r/GUI/AmsTypes.hpp"
#include "slic3r/GUI/BambuSendMapping.hpp"
#include "slic3r/GUI/BambuReprint.hpp"
#include "slic3r/GUI/FilamentCommands.hpp"
#include "slic3r/GUI/AmsDialogPlacement.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PretendPrinter.hpp"
#include "slic3r/GUI/RemoteControl.hpp"
#include "libslic3r/BambuExtruderMap.hpp"
#include "slic3r/GUI/DualNozzleState.hpp"
#include "libslic3r/BambuDualNozzleSync.hpp"
#include "libslic3r/NozzleOverride.hpp"
#include "libslic3r/ToolSlots.hpp"

#include <algorithm>
#include <stdexcept>

using namespace Slic3r;
using namespace Slic3r::GUI;
using nlohmann::json;

// MachineObject::parse_json reads a push_status print report in this order: print.ams
// (parse_ams_report, in its own try since the H3C fix), then vt_tray / vir_slot, then the
// new-protocol fields (parse_new_info: extruders, rack nozzles, chamber, SD card). parse_json itself
// needs the app (presets), so these tests call the two parts it runs, in the same order.
//
// The payloads are made up in the shape of the real reports. No real printer's serial or names.

namespace {

// One tray of an AMS unit; loaded trays carry a Bambu PLA.
json tray(int id, bool loaded)
{
    json t;
    t["id"] = std::to_string(id);
    if (loaded) {
        t["tag_uid"]        = "0000000000000000";
        t["tray_info_idx"]  = "GFA00";
        t["tray_type"]      = "PLA";
        t["tray_sub_brands"] = "PLA Basic";
        t["tray_color"]     = "FFFFFFFF";
        t["tray_weight"]    = "1000";
        t["tray_diameter"]  = "1.75";
        t["nozzle_temp_max"] = "230";
        t["nozzle_temp_min"] = "190";
        t["remain"]         = 80;
        t["k"]              = 0.02f;
        t["n"]              = 1.0f;
        t["cali_idx"]       = -1;
        t["cols"]           = json::array({ "FFFFFFFF" });
        t["ctype"]          = 0;
    }
    return t;
}

json unit(const std::string& id, const std::string& info, int trays, int loaded)
{
    json u;
    u["id"]           = id;
    u["info"]         = info;
    u["humidity"]     = "5";
    u["humidity_raw"] = "30";
    u["temp"]         = "25.0";
    u["dry_time"]     = 0;
    u["tray"]         = json::array();
    for (int i = 0; i < trays; ++i)
        u["tray"].push_back(tray(i, i < loaded));
    return u;
}

// The masked H3C report (PretendPrinter.hpp keeps the one copy). The new-protocol flag strings are made up: empty,
// apart from aux bits 12..13 = 1 (an SD card, normal).
json n10_print()
{
    json p    = json::parse(PretendPrinter::h3c_masked_print());
    p["cfg"]  = "";
    p["fun"]  = "";
    p["aux"]  = "1000";
    p["stat"] = "";
    return p;
}

} // namespace

TEST_CASE("Report bitmasks are read as 64-bit hex and bad values never throw", "[BambuAmsReport]")
{
    long long bits = 7;
    CHECK(MachineObject::parse_hex_bits(json("F0000000"), bits));
    CHECK(bits == 0xF0000000LL);
    CHECK(MachineObject::hex_bit_set(bits, 31));
    CHECK_FALSE(MachineObject::hex_bit_set(bits, 27));

    // All nine AMS 3H slots: bits 28..36.
    CHECK(MachineObject::parse_hex_bits(json("1FF0000000"), bits));
    CHECK(MachineObject::hex_bit_set(bits, 36));
    CHECK_FALSE(MachineObject::hex_bit_set(bits, 37));

    CHECK(MachineObject::parse_hex_bits(json("0x10"), bits));
    CHECK(bits == 16);
    CHECK(MachineObject::parse_hex_bits(json(5), bits));
    CHECK(bits == 5);

    // Not hex, too long, empty, or the wrong JSON type: false, the old value stays.
    CHECK_FALSE(MachineObject::parse_hex_bits(json("zz"), bits));
    CHECK_FALSE(MachineObject::parse_hex_bits(json("11112222333344445"), bits));
    CHECK_FALSE(MachineObject::parse_hex_bits(json(""), bits));
    CHECK_FALSE(MachineObject::parse_hex_bits(json(true), bits));
    CHECK_FALSE(MachineObject::parse_hex_bits(json(), bits));
    CHECK(bits == 5);

    CHECK_FALSE(MachineObject::hex_bit_set(-1, 64));
    CHECK_FALSE(MachineObject::hex_bit_set(-1, -1));

    // What the old stol did with the same mask where long is 32 bits (MSVC).
    if (sizeof(long) == 4)
        CHECK_THROWS_AS(std::stol("F0000000", nullptr, 16), std::out_of_range);
}

// The H3C as parse_json leaves it: the AMS report, then the new-protocol fields. vir_slot is read by
// parse_json itself (not headless), so the nine rack spool holders are set as it would set them.
static void parse_h3c(MachineObject& obj)
{
    const json print = n10_print();
    obj.printer_type = "N10";
    obj.parse_ams_report(print, false);
    obj.parse_new_info(print);
    // The H3C sends vir_slot and no vt_tray, so parse_json turns the old single spool off.
    obj.ams_support_virtual_tray = false;
    obj.vir_slots.clear();
    for (const json& vs : print["vir_slot"]) {
        AmsTray t(vs["id"].get<std::string>());
        obj.vir_slots.push_back(t);
    }
}

TEST_CASE("An H3C report with the AMS 3H loaded is read to the end", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000001", "127.0.0.1" };
    obj.printer_type = "N10";
    const json print = n10_print();

    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK(obj.ams_exist_bits == 0x2000);
    CHECK(obj.tray_exist_bits == 0xF0000000LL);
    CHECK(obj.tray_is_bbl_bits == 0xF0000000LL);
    CHECK(obj.tray_read_done_bits == 0xF0000000LL);
    CHECK(obj.tray_reading_bits == 0);
    CHECK(obj.ams_version == 9340);
    CHECK(obj.m_tray_tar == "1");

    // What parse_json reads after the AMS block, which the overflow used to skip.
    REQUIRE_NOTHROW(obj.parse_new_info(print));
    CHECK(obj.is_enable_np);
    CHECK(obj.m_extder_data.total_extder_count == 1);
    REQUIRE(obj.m_extder_data.extders.size() == 1);
    CHECK(obj.m_extder_data.extders[0].snow.ams_id == "32");
    CHECK(obj.m_extder_data.extders[0].snow.slot_id == "1");
    CHECK(obj.m_nozzle_data.nozzles.size() == 9);
    CHECK(obj.has_nozzle_rack());
    CHECK(obj.chamber_temp == Approx(24.0f));
    CHECK(obj.sdcard_state == MachineObject::SdcardState::HAS_SDCARD_NORMAL);

    // A second push changes nothing.
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK_FALSE(obj.is_ams_need_update);
}

// Other tests of this binary leave a plain wxApp behind, which used to be read as the slicer's own.
TEST_CASE("An AMS report is read with a plain wxApp around", "[BambuAmsReport]")
{
    struct PlainWxApp
    {
        wxAppConsole* saved = wxApp::GetInstance();
        wxApp*        plain = new wxApp();
        PlainWxApp() { wxApp::SetInstance(plain); }
        ~PlainWxApp() { wxApp::SetInstance(saved); delete plain; }
    } app;

    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000001", "127.0.0.1" };
    obj.printer_type = "N10";
    obj.parse_ams_report(n10_print(), false);
    REQUIRE(obj.amsList.count("32") == 1);
    CHECK(obj.amsList.at("32")->trayList.at("0")->type == "PLA");
}

TEST_CASE("The AMS 3H is listed with its nine slots, zones and filaments", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000002", "127.0.0.1" };
    parse_h3c(obj);

    REQUIRE(obj.amsList.size() == 1);
    Ams* ams = obj.amsList["32"];
    REQUIRE(ams != nullptr);
    CHECK(ams->type == GUI::AmsTypes::RACK_A);
    CHECK(ams->is_rack());
    CHECK(ams->nozzle == 0);   // extruder bits 0 in "240002006"
    CHECK(ams->is_exists);     // ams_exist_bits bit 13
    CHECK(obj.has_rack_ams());
    CHECK(GUI::AmsTypes::display_name(ams->type) == "AMS 3H");

    REQUIRE(ams->trayList.size() == 9);
    for (int s = 0; s < 9; ++s) {
        AmsTray* t = ams->trayList[std::to_string(s)];
        REQUIRE(t != nullptr);
        CHECK(t->is_exists == (s < 4)); // tray bits 28..31
        CHECK(t->state == (s < 4 ? 27 : 160));
    }
    AmsTray* black = ams->trayList["0"];
    AmsTray* red   = ams->trayList["1"];
    CHECK(black->type == "PLA");
    CHECK(black->setting_id == "GFA00");
    CHECK(black->color == "000000FF");
    CHECK(black->is_tray_info_ready());
    CHECK(red->color == "DE4343FF");
    CHECK(red->remain_g == -1);
    // Slots 3 and 4 are loaded but not identified: shown as "?".
    CHECK(ams->trayList["2"]->is_exists);
    CHECK_FALSE(ams->trayList["2"]->is_tray_info_ready());
    CHECK_FALSE(ams->trayList["3"]->is_tray_info_ready());

    // Two drying zones; the unit itself reports no humidity or temperature, so it shows the
    // dampest zone's (50 %, level 1, 25.7 C).
    REQUIRE(ams->zones.size() == 2);
    CHECK(ams->zones[0].id == 0);
    CHECK(ams->zones[0].slots == std::vector<int>({ 5, 7 }));
    CHECK(ams->zones[1].slots == std::vector<int>({ 0, 1, 2, 3, 4, 6, 8 }));
    CHECK(ams->zones[1].humidity_raw == 47);
    CHECK(ams->humidity_raw == 50);
    CHECK(ams->humidity == 1);
    CHECK(ams->current_temperature == Approx(25.7f));
}

TEST_CASE("AMS 3H slots and the rack's spool holders are labelled as Bambu Studio labels them", "[BambuAmsReport]")
{
    namespace AD = GUI::AmsDual;
    AD::UnitRef rack;
    rack.ams_id      = "32";
    rack.type        = AD::UNIT_RACK_A;
    rack.slot_count  = 9;
    CHECK(AD::slot_label(rack, 0) == "1");
    CHECK(AD::slot_label(rack, 8) == "9");

    // One extruder, the AMS 3H and nine holders: one side, the AMS first, then "1-Ext".."9-Ext".
    std::vector<AD::UnitRef> units { rack };
    for (int id = 247; id <= 255; ++id) {
        AD::UnitRef u;
        u.ams_id = std::to_string(id);
        u.type   = AD::UNIT_EXT_SPOOL;
        units.push_back(u);
    }
    const std::vector<AD::Side> sides = AD::group_units(units, 1);
    REQUIRE(sides.size() == 1);
    REQUIRE(sides[0].units.size() == 10);
    CHECK(sides[0].units[0].ams_id == "32");
    CHECK(sides[0].units[1].ams_id == "255");
    CHECK(AD::slot_label(sides[0].units[1], 0) == "1-Ext");
    CHECK(AD::slot_label(sides[0].units[9], 0) == "9-Ext");
    CHECK(sides[0].pages.front() == std::vector<int>({ 0 })); // the AMS 3H has a page of its own

    // A two-extruder printer's two holders stay "Ext" (H2D, H2C, X2D).
    AD::UnitRef r255, r254;
    r255.ams_id = "255";
    r255.type   = AD::UNIT_EXT_SPOOL;
    r254.ams_id = "254";
    r254.type   = AD::UNIT_EXT_SPOOL;
    const std::vector<AD::Side> h2d = AD::group_units({ r255, r254 }, 2);
    for (const AD::Side& s : h2d)
        for (const AD::UnitRef& u : s.units)
            CHECK(AD::slot_label(u, 0) == "Ext");

    CHECK(BambuExtruderMap::ams_list_entry("32", "1", true).key == 129);
    CHECK(BambuExtruderMap::ams_list_entry("32", "1", true).tray_name == "2");
    CHECK(BambuExtruderMap::ams_list_entry("0", "1").tray_name == "A2");
}

TEST_CASE("AMS 3P slots and the P3C's spool holders are labelled as Bambu Studio labels them", "[BambuAmsReport]")
{
    namespace AD = GUI::AmsDual;
    AD::UnitRef rack;
    rack.ams_id     = "32";
    rack.type       = AD::UNIT_RACK_B;
    rack.slot_count = 7;
    CHECK(AD::slot_label(rack, 0) == "1");
    CHECK(AD::slot_label(rack, 6) == "7");

    // One extruder, the AMS 3P and seven holders: one side, the AMS first, then "1-Ext".."7-Ext".
    std::vector<AD::UnitRef> units{rack};
    for (int id = 249; id <= 255; ++id) {
        AD::UnitRef u;
        u.ams_id = std::to_string(id);
        u.type   = AD::UNIT_EXT_SPOOL;
        units.push_back(u);
    }
    const std::vector<AD::Side> sides = AD::group_units(units, 1);
    REQUIRE(sides.size() == 1);
    REQUIRE(sides[0].units.size() == 8);
    CHECK(sides[0].units[0].ams_id == "32");
    CHECK(sides[0].units[1].ams_id == "255");
    CHECK(AD::slot_label(sides[0].units[1], 0) == "1-Ext");
    CHECK(AD::slot_label(sides[0].units[7], 0) == "7-Ext");
    CHECK(sides[0].pages.front() == std::vector<int>({0}));
}

TEST_CASE("Sync filaments takes the AMS 3H's loaded slots", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000003", "127.0.0.1" };
    parse_h3c(obj);

    const std::map<int, DynamicPrintConfig> list = GUI::Sidebar::build_filament_ams_list(&obj);
    REQUIRE(list.size() == 9); // the nine slots, keyed 128..136 (ams 32 * 4 + slot)
    CHECK(list.begin()->first == 128);
    CHECK(list.rbegin()->first == 136);

    const DynamicPrintConfig& s1 = list.at(128);
    CHECK(s1.opt_string("filament_id", 0u) == "GFA00");
    CHECK(s1.opt_string("filament_type", 0u) == "PLA");
    CHECK(s1.opt_string("tray_name", 0u) == "1");
    CHECK(s1.opt<ConfigOptionBools>("filament_exist")->get_at(0));
    const DynamicPrintConfig& s2 = list.at(129);
    CHECK(s2.opt_string("filament_id", 0u) == "GFA00");
    CHECK(s2.opt_string("tray_name", 0u) == "2");
    // Slots 3 and 4: loaded, but no filament id, so the sync keeps the preset that is there.
    CHECK(list.at(130).opt_string("filament_id", 0u).empty());
    CHECK(list.at(130).opt<ConfigOptionBools>("filament_exist")->get_at(0));
    // Slots 5..9: empty.
    CHECK_FALSE(list.at(132).opt<ConfigOptionBools>("filament_exist")->get_at(0));
    CHECK(list.at(136).opt_string("tray_name", 0u) == "9");
}

static FilamentInfo job_filament(int id, const std::string& colour)
{
    FilamentInfo f;
    f.id          = id;
    f.type        = "PLA";
    f.color       = colour;
    f.filament_id = "GFA00";
    f.tray_id     = -1;
    return f;
}

static FilamentInfo picked(int id, const std::string& ams, const std::string& slot, int tray)
{
    FilamentInfo f = job_filament(id, "#000000FF");
    f.ams_id       = ams;
    f.slot_id      = slot;
    f.tray_id      = tray;
    return f;
}

// What the send dialog, the phone send and the reprint all write for the printer
// (SelectMachineDialog::get_ams_mapping_result, RemoteSend, BambuReprint: BambuSendMapping::compose).
static void compose_for(const MachineObject& obj, const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& job,
                        std::string& v0, std::string& v1, std::string& info)
{
    BambuSendMapping::ComposeInput in;
    in.project_filament_count = job.size();
    for (size_t i = 0; i < job.size(); ++i)
        in.filament_ids.push_back("GFA00");
    in.blocked_ams_ids = obj.mapping_blocked_ams_ids();
    BambuSendMapping::compose(result, job, in, v0, v1, info);
}

TEST_CASE("The hub names the AMS 3H and marks the slot feeding the toolhead", "[BambuAmsReport][Hub]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000009", "127.0.0.1" };
    parse_h3c(obj);

    const json ams = RemoteControl::ams_json(&obj);
    REQUIRE(ams.size() == 1);
    const json& u = ams[0];
    CHECK(u["id"] == "32");
    // The app's own rule ("AMS " + id + 1) made this "AMS 33".
    CHECK(u["name"] == "AMS 3H");
    REQUIRE(u["trays"].size() == 9);
    // The extruder's snow is AMS 32 slot 1: slot 2, which feeds rack nozzle 2.
    for (int s = 0; s < 9; ++s) {
        const json& t = u["trays"][s];
        CHECK(t["id"] == std::to_string(s));
        CHECK(t.value("active", false) == (s == 1));
    }
}

TEST_CASE("An ordinary AMS gets no name, and its loaded tray is active", "[BambuAmsReport][Hub]")
{
    MachineObject obj { nullptr, "fake-x1", "FAKEX100000009", "127.0.0.1" };
    // An AMS 2 Pro (type 3) with all four slots loaded, on a one-nozzle printer on the old protocol.
    json print;
    print["ams"] = {
        { "ams", json::array({ unit("0", "3", 4, 4) }) },
        { "ams_exist_bits", "1" },
        { "tray_exist_bits", "f" },
    };
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    REQUIRE_FALSE(obj.is_enable_np);
    obj.m_tray_now = "2";

    const json ams = RemoteControl::ams_json(&obj);
    REQUIRE(ams.size() == 1);
    CHECK_FALSE(ams[0].contains("name"));
    REQUIRE(ams[0]["trays"].size() == 4);
    for (int s = 0; s < 4; ++s)
        CHECK(ams[0]["trays"][s].value("active", false) == (s == 2));

    // Nothing loaded: no tray is active.
    obj.m_tray_now = "255";
    for (const json& t : RemoteControl::ams_json(&obj)[0]["trays"])
        CHECK_FALSE(t.contains("active"));
}

TEST_CASE("Each H3C rack nozzle is fed from its AMS 3H slot or its spool holder", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000004", "127.0.0.1" };
    parse_h3c(obj);
    REQUIRE(obj.is_rack_printer());

    // Nozzles 1 and 2 report feeding AMS 3H slots 1 and 2 (snow 0x2000 / 0x2001); nozzles 3..9 their
    // spool holders 253..247 (Bambu Studio sTraverseBindAmsSlot, its get_tray ignoring a holder's slot).
    const std::vector<std::pair<int, int>> bound = obj.rack_bound_slots();
    const std::vector<std::pair<int, int>> want { { 32, 0 }, { 32, 1 }, { 253, 0 }, { 252, 0 }, { 251, 0 },
                                                  { 250, 0 }, { 249, 0 }, { 248, 0 }, { 247, 0 } };
    CHECK(bound == want);

    // Without a snow, a nozzle falls back to its own AMS 3H slot, or, for a TPU-flow nozzle, its holder.
    auto exists = [&obj](int a, int s) { return obj.slot_reported(a, s); };
    GUI::AmsTypes::RackNozzle plain;
    plain.addr = 4;
    CHECK(GUI::AmsTypes::bound_slot(plain, 32, 9, 9, exists).ams_id == 32);
    CHECK(GUI::AmsTypes::bound_slot(plain, 32, 9, 9, exists).slot_id == 4);
    GUI::AmsTypes::RackNozzle tpu = plain;
    tpu.tpu_flow = true;
    CHECK(GUI::AmsTypes::bound_slot(tpu, 32, 9, 9, exists).ams_id == 251);

    // The numbering: 28 + slot on the AMS 3H, the holder's id for a holder; and back.
    CHECK(obj.tray_index_of("32", "0") == 28);
    CHECK(obj.tray_index_of("32", "8") == 36);
    CHECK(obj.tray_index_of("253", "0") == 253);
    std::string a, s;
    CHECK(obj.decode_tray_index(29, a, s));
    CHECK(a == "32");
    CHECK(s == "1");
    CHECK(obj.decode_tray_index(250, a, s));
    CHECK(a == "250");
    CHECK(s == "0");
    CHECK(GUI::AmsTypes::rack_tray_label(29) == "2");
    CHECK(GUI::AmsTypes::rack_tray_label(253) == "3-Ext");
    CHECK(obj.mapping_blocked_ams_ids().empty());
}

TEST_CASE("A two-colour job on AMS 3H slots 1 and 2 is sent as 28 / 29 and {32, 0} / {32, 1}", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000005", "127.0.0.1" };
    parse_h3c(obj);

    const std::vector<FilamentInfo> job { job_filament(0, "#000000FF"), job_filament(1, "#DE4343FF") };
    std::vector<FilamentInfo>       result;
    CHECK(BambuSendMapping::auto_map(&obj, job, {}, {}, result) == 0);
    REQUIRE(result.size() == 2);
    CHECK(result[0].tray_id == 28);
    CHECK(result[0].ams_id == "32");
    CHECK(result[0].slot_id == "0");
    CHECK(result[1].tray_id == 29);
    CHECK(result[1].ams_id == "32");
    CHECK(result[1].slot_id == "1");
    CHECK(obj.is_valid_mapping_result(result, true));

    std::string v0, v1, info;
    compose_for(obj, result, job, v0, v1, info);
    CHECK(v0 == "[28,29]");
    CHECK(v1 == "[{\"ams_id\":32,\"slot_id\":0},{\"ams_id\":32,\"slot_id\":1}]");
    CHECK(info.find("\"ams\":28") != std::string::npos);
    CHECK(info.find("\"ams\":29") != std::string::npos);
    CHECK(info.find("nozzleId") == std::string::npos); // a one-nozzle printer's payload carries none

    // Never the AMS HT's numbers (the old ams_id * 4 + slot would have been 128 / 129): a result that
    // names the AMS 3H with one is given the slot's own number.
    std::vector<FilamentInfo> stale = result;
    stale[0].tray_id = 128;
    stale[1].tray_id = 129;
    CHECK(obj.is_valid_mapping_result(stale, true));
    CHECK(stale[0].tray_id == 28);
    CHECK(stale[1].tray_id == 29);

    // A slot no rack nozzle is fed from now (slot 3: loaded, nozzle 3 is on its holder) is refused.
    std::vector<FilamentInfo> unfed { picked(0, "32", "2", 30) };
    CHECK_FALSE(obj.is_valid_mapping_result(unfed, true));
    CHECK(unfed[0].tray_id == -1);

    // The reprint offers the same slots under the same numbers, so its choices compose alike.
    const std::vector<BambuReprint::Tray> trays = BambuReprint::trays_of(&obj, {});
    std::vector<int> ids;
    for (const BambuReprint::Tray& t : trays)
        ids.push_back(t.tray_id);
    CHECK(ids == std::vector<int>({ 28, 29, 247, 248, 249, 250, 251, 252, 253 }));
    CHECK(trays[0].name == "1");
    CHECK(trays[0].ready);
    CHECK(trays.back().name == "3-Ext");
    CHECK_FALSE(trays.back().ready); // no spool on the holder
}

TEST_CASE("AMS 3H slot 1 and a rack spool holder: 28 and the holder's id", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000006", "127.0.0.1" };
    parse_h3c(obj);
    // A green PLA on holder 253, the one rack nozzle 3 is fed from.
    for (AmsTray& t : obj.vir_slots)
        if (t.id == "253") {
            t.type       = "PLA";
            t.setting_id = "GFA00";
            t.color      = "00AE42FF";
            t.is_exists  = true;
        }

    const std::vector<FilamentInfo> job { job_filament(0, "#000000FF"), job_filament(1, "#00AE42FF") };
    std::vector<FilamentInfo>       result;
    CHECK(BambuSendMapping::auto_map(&obj, job, {}, {}, result) == 0);
    REQUIRE(result.size() == 2);
    CHECK(result[0].tray_id == 28);
    CHECK(result[1].tray_id == 253);
    CHECK(result[1].ams_id == "253");
    CHECK(result[1].slot_id == "0");
    CHECK(obj.is_valid_mapping_result(result, true));

    // Bambu Studio's get_ams_mapping_result: only 254 / 255 go out as -1 in the tray list; holder 253
    // keeps its id there and is {253, 0} in the ams / slot list.
    std::string v0, v1, info;
    compose_for(obj, result, job, v0, v1, info);
    CHECK(v0 == "[28,253]");
    CHECK(v1 == "[{\"ams_id\":32,\"slot_id\":0},{\"ams_id\":253,\"slot_id\":0}]");
}

TEST_CASE("Load, unload and RFID on the H3C are Bambu Studio's hotend-page commands", "[BambuAmsReport]")
{
    using FilamentCommands::rack_change_filament_json;
    CHECK(rack_change_filament_json(true, "32", "1", 215, 220, false).dump() ==
          "{\"ams_id\":32,\"command\":\"ams_change_filament\",\"curr_temp\":215,\"extruder_id\":0,\"slot_id\":1,\"tar_temp\":220,\"target\":32}");
    CHECK(rack_change_filament_json(false, "32", "1", 215, 220, false).dump() ==
          "{\"ams_id\":32,\"command\":\"ams_change_filament\",\"curr_temp\":215,\"extruder_id\":0,\"slot_id\":254,\"tar_temp\":220,\"target\":255}");
    CHECK(rack_change_filament_json(true, "253", "0", -1, 215, true).dump() ==
          "{\"ams_id\":253,\"command\":\"ams_change_filament\",\"curr_temp\":-1,\"extruder_id\":0,\"slot_id\":0,\"tar_temp\":215,\"target\":253}");
    CHECK(rack_change_filament_json(false, "253", "0", -1, 215, true).dump() ==
          "{\"ams_id\":253,\"command\":\"ams_change_filament\",\"curr_temp\":-1,\"extruder_id\":0,\"slot_id\":255,\"tar_temp\":215,\"target\":255}");
    // Other printers keep their command exactly (an H2D AMS slot, the X1C's one spool holder).
    CHECK(FilamentCommands::ams_change_filament_json(true, "0", "2", 210, 220, true).dump() ==
          "{\"ams_id\":0,\"command\":\"ams_change_filament\",\"curr_temp\":210,\"slot_id\":2,\"tar_temp\":220,\"target\":2}");
    CHECK(FilamentCommands::ams_change_filament_json(true, "254", "0", 210, 220, false).dump() ==
          "{\"ams_id\":255,\"command\":\"ams_change_filament\",\"curr_temp\":210,\"slot_id\":0,\"tar_temp\":220,\"target\":255}");
}

TEST_CASE("A printer without a rack AMS maps as before", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h2d", "FAKEH2D0000002", "127.0.0.1" };
    json print;
    print["ams"] = {
        { "ams", json::array({ unit("0", "3", 4, 3), unit("128", "104", 1, 1) }) },
        { "ams_exist_bits", "11" },
        { "tray_exist_bits", "10007" },
        { "version", 2 },
    };
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK_FALSE(obj.has_rack_ams());
    CHECK(obj.mapping_blocked_ams_ids().empty());
    CHECK(obj.amsList["0"]->zones.empty());

    std::vector<FilamentInfo> result;
    BambuSendMapping::auto_map(&obj, { job_filament(0, "#FFFFFFFF") }, {}, {}, result);
    REQUIRE(result.size() == 1);
    CHECK_FALSE(result[0].ams_id.empty());
    CHECK(result[0].tray_id >= 0);
    CHECK(obj.is_valid_mapping_result(result, true));
}

TEST_CASE("An H2D-style AMS report parses as before", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h2d", "FAKEH2D0000001", "127.0.0.1" };
    obj.printer_type = "O1D";

    // An AMS 2 Pro (type 3) on the right extruder (0) with slots 1-3 loaded, and an AMS HT
    // (type 4, id 128) on the left extruder (1) with its slot loaded.
    json print;
    print["ams"] = {
        { "ams", json::array({ unit("0", "3", 4, 3), unit("128", "104", 1, 1) }) },
        { "ams_exist_bits", "11" },
        { "tray_exist_bits", "10007" },
        { "tray_is_bbl_bits", "10007" },
        { "tray_read_done_bits", "10007" },
        { "tray_reading_bits", "0" },
        { "version", 2 },
    };

    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK(obj.ams_exist_bits == 0x11);
    CHECK(obj.tray_exist_bits == 0x10007);
    CHECK(obj.is_ams_need_update);
    REQUIRE(obj.amsList.size() == 2);

    Ams* ams = obj.amsList["0"];
    REQUIRE(ams != nullptr);
    CHECK(ams->type == 3);
    CHECK(ams->nozzle == 0);
    CHECK(ams->is_exists);
    CHECK(ams->humidity == 4); // humidity_raw 30 -> level 4
    REQUIRE(ams->trayList.size() == 4);
    CHECK(ams->trayList["0"]->is_exists);
    CHECK(ams->trayList["2"]->is_exists);
    CHECK_FALSE(ams->trayList["3"]->is_exists);
    CHECK(ams->trayList["0"]->type == "PLA");
    CHECK(ams->trayList["0"]->setting_id == "GFA00");
    CHECK(ams->trayList["0"]->color == "FFFFFFFF");
    CHECK(ams->trayList["0"]->remain == 80);
    CHECK(ams->trayList["3"]->type.empty());

    Ams* ht = obj.amsList["128"];
    REQUIRE(ht != nullptr);
    CHECK(ht->type == 4);
    CHECK(ht->nozzle == 1);
    CHECK(ht->is_exists);
    REQUIRE(ht->trayList.size() == 1);
    CHECK(ht->trayList["0"]->is_exists);

    // The same report again changes nothing, and a unit that disappears is removed.
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK_FALSE(obj.is_ams_need_update);
    print["ams"]["ams"]       = json::array({ unit("0", "3", 4, 3) });
    print["ams"]["ams_exist_bits"] = "1";
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK(obj.amsList.size() == 1);
    CHECK(obj.amsList.count("128") == 0);
}

TEST_CASE("A report without an ams block leaves the AMS state alone", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-x1c", "FAKEX1C0000001", "127.0.0.1" };
    obj.ams_exist_bits = 1;
    REQUIRE_NOTHROW(obj.parse_ams_report(json::object(), false));
    REQUIRE_NOTHROW(obj.parse_ams_report(json { { "ams", "x" } }, false));
    CHECK(obj.ams_exist_bits == 1);
}

// ---- Sync nozzle sizes on the H3C (owner bug 2026-11-13) -------------------------------------------------------
// The H3C mounts no nozzle between prints: its extruder's hnow (0) names none of the reported nozzles, which all sit
// in the rack (ids 0x10..0x18, addr_id 0..8). "Sync nozzle sizes" said "The printer did not report its nozzle sizes."
// because it read only the mounted nozzle's size; the rack's sizes now give the extruder's size and the nine slots.

static DualNozzleSync::PrinterState reported_nozzles(const MachineObject& obj)
{
    DualNozzleSync::PrinterState s;
    s.physical_extruder_map = { 0 }; // the H3C profile's
    DualNozzle::add_reported_nozzles(s, &obj);
    return s;
}

TEST_CASE("H3C: Sync nozzle sizes reads the extruder's size and the nine rack slots", "[BambuAmsReport][NozzleSync]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000010", "127.0.0.1" };
    parse_h3c(obj);

    REQUIRE(obj.m_extder_data.extders.size() == 1);
    CHECK(obj.m_extder_data.extders[0].current_nozzle_diameter == Approx(0.f)); // nothing mounted
    REQUIRE(obj.m_nozzle_data.nozzles.size() == 9);
    for (const Nozzle& n : obj.m_nozzle_data.nozzles) {
        CHECK(n.on_rack());
        CHECK(n.exist);
        CHECK(n.addr_id == n.id - 0x10);
    }

    const DualNozzleSync::PrinterState s = reported_nozzles(obj);
    REQUIRE(s.nozzles.size() == 9);
    // What the old sync read: no mounted nozzle, so nothing.
    CHECK(reported_extruder_nozzle_sizes(s, 1) == std::vector<double>{ 0. });
    // Now: the first rack position's size.
    CHECK(reported_sync_nozzle_sizes(s, 1) == std::vector<double>{ 0.4 });

    // The nine slots in rack order, slot 8 the TPU 2.85 nozzle ("HT01"), as the H3C profile's default.
    const std::vector<std::vector<RackNozzle>> layout = reported_rack_nozzles(s, 1);
    REQUIRE(layout.size() == 1);
    REQUIRE(layout[0].size() == 9);
    CHECK(layout[0][7].volume_type == nvtTPU285);
    CHECK(rack_override_from_reported(layout, { "" }, { int(nvtStandard) }, { 9 }) ==
          std::vector<std::string>{ "0.4,0.4,0.4,0.4,0.4,0.4,0.4,0.4:tpu285,0.4" });
}

TEST_CASE("H3C: rack nozzles stay at their rack positions", "[BambuAmsReport][NozzleSync]")
{
    json print = n10_print();
    json& info = print["device"]["nozzle"]["info"];
    // Report order is not rack order, and sizes differ per position.
    for (json& n : info) {
        const int addr = n["addr_id"].get<int>();
        if (addr == 0) n["diameter"] = 0.6;
        if (addr == 1) n["diameter"] = 0.2;
        if (addr == 2) n["type"] = "HH01"; // High Flow
    }
    std::reverse(info.begin(), info.end());
    // Position 4 is empty: its "exist" bit (id 0x14 = 20) is clear.
    print["device"]["nozzle"]["exist"] = 33488896 & ~(1 << 20);

    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000011", "127.0.0.1" };
    obj.printer_type = "N10";
    obj.parse_ams_report(print, false);
    obj.parse_new_info(print);

    const DualNozzleSync::PrinterState s = reported_nozzles(obj);
    CHECK(s.nozzles.size() == 8); // the empty position is not a nozzle
    CHECK(reported_sync_nozzle_sizes(s, 1) == std::vector<double>{ 0.6 });

    const std::vector<std::vector<RackNozzle>> layout = reported_rack_nozzles(s, 1);
    REQUIRE(layout.size() == 1);
    REQUIRE(layout[0].size() == 9);
    CHECK(layout[0][4].diameter == Approx(0.)); // a gap, not the next nozzle moved up
    CHECK(layout[0][5].diameter == Approx(0.4));
    // The empty position keeps the slot the project has there; the rest come from the printer.
    CHECK(rack_override_from_reported(layout, { "0.4,0.4,0.4,0.4,0.8,0.4,0.4,0.4,0.4" }, { int(nvtStandard) }, { 9 }) ==
          std::vector<std::string>{ "0.6,0.2,0.4:high_flow,0.4,0.8,0.4,0.4,0.4:tpu285,0.4" });
    // With no slot there yet it takes the first reported size.
    CHECK(rack_override_from_reported(layout, { "" }, { int(nvtStandard) }, { 9 }) ==
          std::vector<std::string>{ "0.6,0.2,0.4:high_flow,0.4,0.6,0.4,0.4,0.4:tpu285,0.4" });
    // reported_rack_layout leaves the gap out.
    CHECK(reported_rack_layout(s, 1)[0].size() == 8);
}

TEST_CASE("H2C-style racks without addr_id read as before", "[BambuAmsReport][NozzleSync]")
{
    // Two mounted nozzles (ids 0, 1) and rack ids 0x11..0x15 without addr_id: the mounted nozzle first, then the rack
    // nozzles in id order, no gaps (the H2C path is unchanged).
    json print = n10_print();
    json& dev  = print["device"];
    dev["extruder"] = json::parse(R"({"info":[{"hnow":0,"hpre":0,"htar":0,"id":0,"info":1545,"snow":65535,"spre":65535,
        "star":65535,"stat":2048,"temp":33},{"hnow":1,"hpre":1,"htar":1,"id":1,"info":1048,"snow":65279,"spre":65279,
        "star":65279,"stat":0,"temp":29}],"state":32770})");
    json nozzles = json::array();
    auto add = [&nozzles](int id, double d, const char* type) {
        nozzles.push_back({ { "id", id }, { "diameter", d }, { "type", type }, { "stat", 0 }, { "tm", 350 }, { "wear", 0 } });
    };
    add(18, 0.6, "HS01");
    add(0, 0.4, "HS01");
    add(1, 0.4, "HS01");
    add(17, 0.2, "HS01");
    add(21, 0.8, "HH01");
    dev["nozzle"] = { { "exist", 4063235 }, { "info", nozzles }, { "src_id", 16 }, { "state", 0 }, { "tar_id", 16 } };

    MachineObject obj { nullptr, "fake-h2c", "FAKEO1C000001", "127.0.0.1" };
    obj.printer_type = "O1C2";
    obj.parse_new_info(print);
    REQUIRE(obj.m_extder_data.extders.size() == 2);
    CHECK(obj.m_extder_data.extders[0].current_nozzle_diameter == Approx(0.4f));

    DualNozzleSync::PrinterState s;
    s.physical_extruder_map = { 1, 0 };
    DualNozzle::add_reported_nozzles(s, &obj);
    CHECK(s.nozzles.size() == 5);
    // Rack nozzles belong to physical 0 = logical 1 here; the mounted size wins over the rack.
    CHECK(reported_sync_nozzle_sizes(s, 2) == reported_extruder_nozzle_sizes(s, 2));
    const std::vector<std::vector<RackNozzle>> layout = reported_rack_nozzles(s, 2);
    REQUIRE(layout.size() == 2);
    CHECK(layout[0].empty());
    REQUIRE(layout[1].size() == 4);
    CHECK(reported_rack_layout(s, 2)[1] == std::vector<double>{ 0.4, 0.2, 0.6, 0.8 });
}

TEST_CASE("AMS Slots picker: a nine-slot AMS 3H row is wide enough for all nine slots", "[BambuAmsReport][MappingPopup]")
{
    using namespace Slic3r::GUI::AmsTypes;
    // Four-slot units, the AMS HT and the external holders keep the old 230 DIP row.
    CHECK(mapping_container_width_dip(1) == 230);
    CHECK(mapping_container_width_dip(4) == 230);
    // Bambu Studio MappingContainer: 54 per slot + 20.
    CHECK(mapping_container_width_dip(9) == 506);
    CHECK(mapping_container_width_dip(5) == 290);
    // add_ams_mapping lays out a 6 DIP lead and 6 + 47.6 DIP per slot: all nine fit.
    const double nine_items = 6 + 9 * (6 + 68 * 0.7);
    CHECK(nine_items <= mapping_container_width_dip(9));
    // ... which the old fixed 230 DIP row cut off after four and a half slots.
    CHECK((230 - 6) / (6 + 68 * 0.7) < 5.0);
}

TEST_CASE("AMS Slots picker stays on the screen", "[BambuAmsReport][MappingPopup]")
{
    using namespace Slic3r::GUI::AmsTypes;
    const ScreenRect work{0, 0, 1920, 1040}; // 1080p minus the taskbar
    SECTION("below the filament when it fits")
    {
        const ScreenPoint p = mapping_popup_origin({100, 200, 60, 40}, 520, 260, work);
        CHECK(p.x == 100);
        CHECK(p.y == 240);
    }
    SECTION("moved left from the right edge")
    {
        const ScreenPoint p = mapping_popup_origin({1800, 200, 60, 40}, 520, 260, work);
        CHECK(p.x == 1920 - 520);
        CHECK(p.y == 240);
    }
    SECTION("flipped above near the bottom")
    {
        const ScreenPoint p = mapping_popup_origin({100, 900, 60, 40}, 520, 260, work);
        CHECK(p.y == 900 - 260);
    }
    SECTION("kept on the work area when it fits neither above nor below")
    {
        const ScreenPoint p = mapping_popup_origin({100, 100, 60, 40}, 520, 1000, work);
        CHECK(p.y == 40);
        CHECK(p.y + 1000 <= 1040);
    }
    SECTION("a second monitor's offset work area")
    {
        const ScreenPoint p = mapping_popup_origin({3800, 200, 60, 40}, 520, 260, {1920, 0, 1920, 1040});
        CHECK(p.x == 3840 - 520);
    }
    SECTION("wider than the work area starts at its left edge")
    {
        const ScreenPoint p = mapping_popup_origin({100, 200, 60, 40}, 2000, 260, work);
        CHECK(p.x == 0);
    }
}

TEST_CASE("The AMS slot dialog is kept whole on the screen", "[BambuAmsReport][AmsFilamentSetting]")
{
    using GUI::AmsDialogPlacement::clamp_to_area;
    const wxRect screen(0, 0, 1920, 1040);
    // Already on screen: unchanged.
    CHECK(clamp_to_area(wxRect(100, 200, 400, 500), screen) == wxRect(100, 200, 400, 500));
    // Placed above the top (AMS panel near the top, y - 40) or past the right / bottom edge.
    CHECK(clamp_to_area(wxRect(100, -30, 400, 500), screen) == wxRect(100, 0, 400, 500));
    CHECK(clamp_to_area(wxRect(1800, 900, 400, 500), screen) == wxRect(1520, 540, 400, 500));
    // Off every display (a monitor that was unplugged): pulled back onto this one.
    CHECK(clamp_to_area(wxRect(-3000, 5000, 400, 500), screen) == wxRect(0, 540, 400, 500));
    // A second display to the left, at negative coordinates.
    CHECK(clamp_to_area(wxRect(-100, 10, 400, 500), wxRect(-1920, 0, 1920, 1040)) == wxRect(-400, 10, 400, 500));
    // Taller than the screen: the top stays visible.
    CHECK(clamp_to_area(wxRect(10, 10, 400, 2000), screen).y == 0);
    // No area known: left alone.
    CHECK(clamp_to_area(wxRect(5, 6, 7, 8), wxRect()) == wxRect(5, 6, 7, 8));
}

TEST_CASE("A failed PA table answer settles the cali version, so it is not asked for again every push", "[BambuAmsReport]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000009", "127.0.0.1" };
    obj.printer_type = "N10";
    obj.cali_version = 3;
    CHECK(obj.pa_tab_request_due());

    // The H3C answers the panel's request with result "fail" / "Cann't find".
    obj.note_pa_tab_reply(false);
    CHECK_FALSE(obj.pa_tab_request_due());
    CHECK_FALSE(obj.has_get_pa_calib_tab);

    // A new calibration version asks again; a successful answer marks the table as read.
    obj.cali_version = 4;
    CHECK(obj.pa_tab_request_due());
    obj.note_pa_tab_reply(true);
    CHECK_FALSE(obj.pa_tab_request_due());
    CHECK(obj.has_get_pa_calib_tab);

    // Selecting the printer again (MonitorPanel) resets last_cali_version and asks once more.
    obj.last_cali_version = -1;
    CHECK(obj.pa_tab_request_due());
}

TEST_CASE("A slot has a spool until a report says it was taken out", "[BambuAmsReport][AmsFilamentSetting]")
{
    MachineObject obj { nullptr, "fake-x1", "FAKEX100000010", "192.0.2.10" };
    json print;
    print["ams"] = {
        { "ams", json::array({ unit("0", "3", 4, 4), unit("128", "104", 1, 1) }) },
        { "ams_exist_bits", "11" },
        { "tray_exist_bits", "1000f" },
    };
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    for (int slot = 0; slot < 4; ++slot)
        CHECK(obj.slot_has_spool(0, slot));
    CHECK(obj.slot_has_spool(128, 0));

    // Slot 3 and the AMS HT's one slot are emptied.
    print["ams"]["tray_exist_bits"] = "b";
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK(obj.slot_has_spool(0, 0));
    CHECK(obj.slot_has_spool(0, 1));
    CHECK_FALSE(obj.slot_has_spool(0, 2));
    CHECK(obj.slot_has_spool(0, 3));
    CHECK_FALSE(obj.slot_has_spool(128, 0));

    // A slot or a unit the printer does not list.
    CHECK_FALSE(obj.slot_has_spool(0, 4));
    CHECK_FALSE(obj.slot_has_spool(1, 0));

    // A spool holder cannot tell.
    CHECK(obj.slot_has_spool(254, 0));
    CHECK(obj.slot_has_spool(255, 0));

    // The unit is unplugged.
    print["ams"]["ams_exist_bits"] = "10";
    print["ams"]["ams"]            = json::array({ unit("128", "104", 1, 1) });
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK_FALSE(obj.slot_has_spool(0, 0));
}

TEST_CASE("The AMS 3H's slots and the H3C's spool holders say whether they can be set up", "[BambuAmsReport][AmsFilamentSetting]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000010", "192.0.2.11" };
    parse_h3c(obj);
    REQUIRE(obj.has_rack_ams());
    int rack = -1;
    for (const auto& kv : obj.amsList)
        if (kv.second->is_rack())
            rack = std::atoi(kv.first.c_str());
    REQUIRE(rack >= 0);
    // tray_exist_bits F0000000: the first four of the nine slots hold a spool.
    for (int slot = 0; slot < 4; ++slot)
        CHECK(obj.slot_has_spool(rack, slot));
    CHECK_FALSE(obj.slot_has_spool(rack, 4));
    for (int holder = 247; holder <= 255; ++holder)
        CHECK(obj.slot_has_spool(holder, 0));
}

TEST_CASE("An axis is at home when the printer says so or says nothing", "[BambuAmsReport][DeviceControls]")
{
    MachineObject obj { nullptr, "fake-x1", "FAKEX100000011", "192.0.2.12" };
    const std::vector<std::string> axes { "X", "Y", "Z" };

    // Nothing reported yet, or a printer that leaves the field at 0 (Bambu Studio's rule).
    for (int flag : { -1, 0 }) {
        obj.home_flag = flag;
        for (const std::string& axis : axes)
            CHECK(obj.is_axis_at_home(axis));
    }

    obj.home_flag = 256 | 2; // only Y
    CHECK_FALSE(obj.is_axis_at_home("X"));
    CHECK(obj.is_axis_at_home("Y"));
    CHECK_FALSE(obj.is_axis_at_home("Z"));

    obj.home_flag = 256 | 7;
    for (const std::string& axis : axes)
        CHECK(obj.is_axis_at_home(axis));
}

// What the drying window and the start command take as loaded, read from a report: every spool in the unit, each with
// the filament it was given.
TEST_CASE("The drying check sees every spool a report puts in the unit", "[BambuAmsReport][AmsDrying]")
{
    MachineObject obj { nullptr, "fake-h2d", "FAKEH2D00000001", "127.0.0.1" };
    json petg = tray(1, true);
    petg["tray_type"]     = "PETG";
    petg["tray_info_idx"] = "GFG99";
    json unnamed = tray(3, true);
    unnamed["tray_type"]     = "";
    unnamed["tray_info_idx"] = "";
    json pro = unit("0", "3", 4, 0), ht = unit("128", "4", 1, 1); // AMS 2 Pro, AMS HT
    pro["tray"] = json::array({ tray(0, false), petg, tray(2, true), unnamed });
    json print;
    print["ams"]["ams"]             = json::array({ pro, ht });
    print["ams"]["ams_exist_bits"]  = "11";
    print["ams"]["tray_exist_bits"] = "1000e"; // A2, A3, A4 and the AMS HT's slot
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));

    const std::vector<AmsDrying::LoadedSlot> loaded = obj.ams_loaded_slots("0");
    REQUIRE(loaded.size() == 3);
    CHECK(loaded[0].slot == "A2");
    CHECK(loaded[0].type == "PETG");
    CHECK(loaded[1].slot == "A3");
    CHECK(loaded[1].type == "PLA");
    CHECK(loaded[2].slot == "A4");
    CHECK(loaded[2].type.empty());
    const std::vector<AmsDrying::LoadedSlot> in_ht = obj.ams_loaded_slots("128");
    REQUIRE(in_ht.size() == 1);
    CHECK(in_ht[0].type == "PLA");
    CHECK(obj.ams_loaded_slots("7").empty());

    // Refused before anything is sent, whatever the caller asks for.
    CHECK(obj.command_ams_filament_drying_start(128, "PA-CF", 85, 12, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(0, "PETG", 65, 12, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(7, "PLA", 45, 12, false) == -1);
}

// Made-up AMS 2 Pro and AMS HT reports: hour range, start payload, and a firmware that still caps at 24 h.
// Nothing is published: a refused start returns -1 before publish_json, and an accepted start is only built.
TEST_CASE("Fake printer drying accepts 1 to 72 hours and respects a lower firmware cap", "[BambuAmsReport][AmsDrying]")
{
    MachineObject obj { nullptr, "fake-h2d", "FAKEH2D00000002", "127.0.0.1" };
    json pro = unit("0", "3", 4, 1), ht = unit("128", "4", 1, 1); // AMS 2 Pro, AMS HT, PLA in the first slot
    json print;
    print["ams"]["ams"]             = json::array({ pro, ht });
    print["ams"]["ams_exist_bits"]  = "11";
    print["ams"]["tray_exist_bits"] = "10001"; // A1 and the AMS HT slot
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    REQUIRE(obj.amsList.count("0") == 1);
    REQUIRE(obj.amsList.count("128") == 1);

    const int n3f = obj.amsList["0"]->type, n3s = obj.amsList["128"]->type;
    CHECK(n3f == AmsDual::UNIT_N3F);
    CHECK(n3s == AmsDual::UNIT_N3S);

    auto payload_hours = [&](int ams_id, int hours) {
        Ams *ams = obj.amsList[std::to_string(ams_id)];
        const json j = AmsDrying::start_command("1", ams_id, ams->type, "PLA", 45, hours, false, false,
                                                obj.ams_loaded_slots(std::to_string(ams_id)), ams->dry.firmware_max_hours);
        return j.is_null() ? 0 : j["print"]["duration"].get<int>();
    };

    CHECK(payload_hours(0, 1) == 1);
    CHECK(payload_hours(0, 24) == 24);
    CHECK(payload_hours(0, 36) == 36);
    CHECK(payload_hours(0, 72) == 72);
    CHECK(payload_hours(128, 1) == 1);
    CHECK(payload_hours(128, 24) == 24);
    CHECK(payload_hours(128, 36) == 36);
    CHECK(payload_hours(128, 72) == 72);

    // 0 and 73 never leave the slicer.
    CHECK(obj.command_ams_filament_drying_start(0, "PLA", 45, 0, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(0, "PLA", 45, 73, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(128, "PLA", 45, 0, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(128, "PLA", 45, 73, false) == -1);

    // Older firmware reports a 24 h cap on the unit: 36 h is refused, 24 h still builds.
    pro["dry_max_duration"] = 24;
    ht["dry_max_duration"]  = 24;
    print["ams"]["ams"]     = json::array({ pro, ht });
    REQUIRE_NOTHROW(obj.parse_ams_report(print, false));
    CHECK(obj.amsList["0"]->dry.firmware_max_hours == 24);
    CHECK(obj.amsList["128"]->dry.firmware_max_hours == 24);
    CHECK(payload_hours(0, 24) == 24);
    CHECK(payload_hours(0, 36) == 0);
    CHECK(payload_hours(128, 36) == 0);
    CHECK(obj.command_ams_filament_drying_start(0, "PLA", 45, 36, false) == -1);
    CHECK(obj.command_ams_filament_drying_start(128, "PLA", 45, 36, false) == -1);

    // Print-time temperature cap is unchanged at 36 h: PETG in the AMS 2 Pro may not go above 55 degC.
    MachineObject printing { nullptr, "fake-h2d", "FAKEH2D00000003", "127.0.0.1" };
    json petg_slot = tray(0, true);
    petg_slot["tray_type"]     = "PETG";
    petg_slot["tray_info_idx"] = "GFG99";
    json pro_petg              = unit("0", "3", 4, 0);
    pro_petg["tray"]           = json::array({ petg_slot, tray(1, false), tray(2, false), tray(3, false) });
    json print_petg;
    print_petg["ams"]["ams"]             = json::array({ pro_petg });
    print_petg["ams"]["ams_exist_bits"]  = "1";
    print_petg["ams"]["tray_exist_bits"] = "1";
    REQUIRE_NOTHROW(printing.parse_ams_report(print_petg, false));
    const std::vector<AmsDrying::LoadedSlot> loaded = printing.ams_loaded_slots("0");
    REQUIRE(loaded.size() == 1);
    CHECK(loaded[0].type == "PETG");
    CHECK_FALSE(AmsDrying::start_command("1", 0, AmsDual::UNIT_N3F, "PETG", 55, 36, false, true, loaded).is_null());
    CHECK(AmsDrying::start_command("1", 0, AmsDual::UNIT_N3F, "PETG", 65, 36, false, true, loaded).is_null());

    // A printer-wide cap on print.ams is applied to every heated unit.
    MachineObject capped { nullptr, "fake-h2d", "FAKEH2D00000004", "127.0.0.1" };
    json print_cap;
    print_cap["ams"]["ams"]              = json::array({ unit("0", "3", 4, 1), unit("128", "4", 1, 1) });
    print_cap["ams"]["ams_exist_bits"]   = "11";
    print_cap["ams"]["tray_exist_bits"]  = "10001";
    print_cap["ams"]["dry_max_duration"] = 24;
    REQUIRE_NOTHROW(capped.parse_ams_report(print_cap, false));
    CHECK(capped.amsList["0"]->dry.firmware_max_hours == 24);
    CHECK(capped.amsList["128"]->dry.firmware_max_hours == 24);
    CHECK(capped.command_ams_filament_drying_start(0, "PLA", 45, 36, false) == -1);
}
