// A Bambu job sent without the AMS (the printer has none, or it is switched off for the job) on a
// printer whose spool holders each feed their own nozzle. It used to go out without a filament
// mapping, or with the first filament's colour and material only. Checked here is what the send
// dialog, the phone's send and the phone's reprint hand over for such a job: ams_mapping,
// ams_mapping2, ams_mapping_info, use_ams and the H2C's nozzle mapping request. The expected values
// follow Bambu Studio's public source (SelectMachine.cpp do_ams_mapping, get_ams_mapping_result,
// on_send_print). No printer is involved and nothing is sent.

#include <catch2/catch.hpp>

// The wx / Windows headers first, as every GUI source has them (see bambu_reprint_tests.cpp).
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/BambuReprint.hpp"
#include "slic3r/GUI/BambuSendMapping.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/PretendPrinter.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
using nlohmann::json;

namespace {

const std::vector<int> TWO_EXTRUDERS { 1, 0 }; // physical_extruder_map of every two-extruder profile

FilamentInfo filament(int id, const std::string& type, const std::string& colour)
{
    FilamentInfo f;
    f.id          = id;
    f.type        = type;
    f.color       = colour;
    f.filament_id = type == "PETG" ? "GFG00" : "GFA00";
    f.tray_id     = -1;
    return f;
}

void put_spool(MachineObject& obj, const std::string& holder, const std::string& type, const std::string& colour)
{
    for (AmsTray& t : obj.vir_slots)
        if (t.id == holder) {
            t.type       = type;
            t.color      = colour;
            t.setting_id = type == "PETG" ? "GFG00" : "GFA00";
            t.is_exists  = true;
        }
}

// A two-extruder printer (H2D, H2C, X2D): two spool holders with no spool set, no AMS.
struct TwoExtruders
{
    MachineObject obj { nullptr, "fake-h2d", "FAKEH2D0009", "127.0.0.1" };
    TwoExtruders()
    {
        obj.printer_type                     = "O1D";
        obj.m_extder_data.total_extder_count = 2;
        obj.vir_slots                        = { AmsTray("255"), AmsTray("254") };
    }
    // An AMS on the right extruder, with the very filaments the jobs below want.
    void add_ams()
    {
        Ams* a       = new Ams("0", 0, 1);
        a->is_exists = true;
        int slot     = 0;
        for (const char* colour : { "FFFFFFFF", "C12E1FFF" }) {
            AmsTray* t    = new AmsTray(std::to_string(slot++));
            t->type       = "PLA";
            t->color      = colour;
            t->setting_id = "GFA00";
            t->is_exists  = true;
            a->trayList[t->id] = t;
        }
        obj.amsList["0"]   = a;
        obj.ams_exist_bits = 1;
    }
};

// An H3C as it reports itself, its spool holders empty; without its AMS 3H when asked.
void read_h3c(MachineObject& obj, bool with_ams)
{
    json print = json::parse(PretendPrinter::h3c_masked_print());
    // The recording lacks the flag strings, without which parse_new_info reads no nozzles.
    print["cfg"] = print["fun"] = print["stat"] = "";
    print["aux"] = "1000";
    obj.printer_type = "N10";
    if (with_ams)
        obj.parse_ams_report(print, false);
    obj.parse_new_info(print);
    obj.ams_support_virtual_tray = false;
    obj.vir_slots.clear();
    for (const json& vs : print["vir_slot"])
        obj.vir_slots.push_back(AmsTray(vs["id"].get<std::string>()));
}

struct Sent
{
    std::vector<FilamentInfo> result;
    std::string               v0, v1, info;
    bool                      complete { false };
};

// What the three senders do with such a job.
Sent without_ams(MachineObject& obj, const std::vector<FilamentInfo>& job, const std::vector<int>& filament_map, size_t project_filaments)
{
    Sent s;
    BambuSendMapping::map_to_spool_holders(&obj, job, filament_map, TWO_EXTRUDERS, s.result);
    BambuSendMapping::ComposeInput in;
    in.project_filament_count = project_filaments;
    in.filament_ids.assign(project_filaments, "GFA00");
    in.nozzle_filament_map = filament_map;
    in.blocked_ams_ids     = obj.mapping_blocked_ams_ids();
    s.complete             = BambuSendMapping::compose(s.result, job, in, s.v0, s.v1, s.info);
    return s;
}

BambuReprint::Job archived(const char* name)
{
    return BambuReprint::load_job((boost::filesystem::path(TEST_DATA_DIR) / "bambu_reprint" / name).string());
}

BambuReprint::Env defaults()
{
    BambuReprint::Env env;
    env.remembered   = [](const char*) { return true; };
    env.required_hrc = [](const std::string&) { return 0; };
    return env;
}

// The phone's preview, plate send with chosen slots and reprint, on `obj`.
BambuReprint::Evaluation evaluate_on(MachineObject& obj, const BambuReprint::Job& job, const BambuReprint::Request& req)
{
    BambuReprint::Printer pr;
    pr.id                 = "FAKE0001";
    pr.name               = "Workshop";
    pr.model              = job.printer_model_id;
    pr.online             = true;
    pr.lan_mode           = true;
    pr.access_code_known  = true;
    pr.lan_route          = true;
    pr.extruder_count     = obj.m_extder_data.total_extder_count;
    pr.has_ams            = obj.has_ams();
    pr.nozzle_rack        = job.printer_model_id == "O1C2";
    pr.sdcard             = 1;
    pr.diameters.assign(job.dual() ? 2 : 1, { 0.4 });
    pr.nozzle_hrc.assign(job.dual() ? 2 : 1, 0);
    pr.trays              = BambuReprint::trays_of(&obj, job.physical_extruder_map);
    pr.maps_spool_holders = BambuSendMapping::spool_holders_feed_nozzles(&obj, job.filament_infos(), job.filament_map);
    return BambuReprint::evaluate(pr, job, req, defaults(), BambuReprint::automatic_mapping(&obj, job, req));
}

} // namespace

TEST_CASE("two extruders without an AMS: every filament names the spool holder of its nozzle", "[SpoolHolderMapping]")
{
    TwoExtruders p;
    put_spool(p.obj, "254", "PLA", "FFFFFFFF");
    put_spool(p.obj, "255", "PLA", "C12E1FFF");
    REQUIRE_FALSE(p.obj.has_ams());
    const FilamentInfo white = filament(0, "PLA", "#FFFFFFFF"), red = filament(1, "PLA", "#C12E1FFF");

    SECTION("one filament on the left nozzle")
    {
        const Sent s = without_ams(p.obj, { white }, { 1 }, 1);
        CHECK(s.complete);
        CHECK(json::parse(s.v0) == json::parse("[-1]"));
        CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":254,"slot_id":0}])"));
        CHECK(json::parse(s.info) == json::parse(R"([{"ams":254,"filamentId":"GFA00","filamentType":"PLA","nozzleId":1,
                                                     "sourceColor":"#FFFFFFFF","targetColor":"FFFFFFFF"}])"));
        CHECK_FALSE(BambuSendMapping::spool_holders_use_ams(p.obj.has_ams(), s.result));
        std::vector<FilamentInfo> checked = s.result;
        CHECK(p.obj.is_valid_mapping_result(checked, true));
    }
    SECTION("one filament on the right nozzle")
    {
        const Sent s = without_ams(p.obj, { red }, { 2, 2 }, 2);
        CHECK(s.complete);
        CHECK(json::parse(s.v0) == json::parse("[-1, -1]"));
        // The project's other filament is not in the job: no slot.
        CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":255,"slot_id":255},{"ams_id":255,"slot_id":0}])"));
        const json info = json::parse(s.info);
        REQUIRE(info.size() == 2);
        CHECK(info[0]["ams"] == -1);
        CHECK(info[1]["ams"] == 255);
        CHECK(info[1]["nozzleId"] == 0);
        CHECK(info[1]["targetColor"] == "C12E1FFF");
    }
    SECTION("one filament on each nozzle")
    {
        const Sent s = without_ams(p.obj, { white, red }, { 1, 2 }, 2);
        CHECK(s.complete);
        CHECK(json::parse(s.v0) == json::parse("[-1, -1]"));
        CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":254,"slot_id":0},{"ams_id":255,"slot_id":0}])"));
        const json info = json::parse(s.info);
        REQUIRE(info.size() == 2);
        CHECK(info[0]["ams"] == 254);
        CHECK(info[0]["nozzleId"] == 1);
        CHECK(info[1]["ams"] == 255);
        CHECK(info[1]["nozzleId"] == 0);
        CHECK(BambuSendMapping::wrong_extruder(&p.obj, s.result, { 1, 2 }, TWO_EXTRUDERS).empty());
        CHECK(BambuSendMapping::holder_notices(s.result, { white, red }, BambuSendMapping::spool_holder_types(&p.obj)).empty());
    }
}

TEST_CASE("two extruders with the AMS switched off: no AMS slot is named", "[SpoolHolderMapping]")
{
    TwoExtruders p;
    p.add_ams();
    REQUIRE(p.obj.has_ams());
    const Sent s = without_ams(p.obj, { filament(0, "PLA", "#FFFFFFFF"), filament(1, "PLA", "#C12E1FFF") }, { 1, 2 }, 2);
    CHECK(s.complete);
    CHECK(json::parse(s.v0) == json::parse("[-1, -1]"));
    CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":254,"slot_id":0},{"ams_id":255,"slot_id":0}])"));
    CHECK_FALSE(BambuSendMapping::spool_holders_use_ams(p.obj.has_ams(), s.result));
}

TEST_CASE("a spool holder the printer knows nothing about, or something else about, is still named", "[SpoolHolderMapping]")
{
    TwoExtruders                    p;
    const std::vector<FilamentInfo> job { filament(0, "PLA", "#FFFFFFFF"), filament(1, "PETG", "#000000FF") };

    SECTION("no spool set on either holder")
    {
        const Sent s = without_ams(p.obj, job, { 1, 2 }, 2);
        CHECK(s.complete);
        CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":254,"slot_id":0},{"ams_id":255,"slot_id":0}])"));
        CHECK(json::parse(s.info)[1]["targetColor"] == "000000FF");
        // Nothing is known to be wrong, so nothing is said.
        CHECK(BambuSendMapping::holder_notices(s.result, job, BambuSendMapping::spool_holder_types(&p.obj)).empty());
    }
    SECTION("PLA set where the job wants PETG")
    {
        put_spool(p.obj, "255", "PLA", "FFFFFFFF");
        const Sent s = without_ams(p.obj, job, { 1, 2 }, 2);
        CHECK(s.complete);
        CHECK(json::parse(s.v1)[1] == json::parse(R"({"ams_id":255,"slot_id":0})"));
        CHECK(json::parse(s.info)[1]["filamentType"] == "PETG");
        const auto notices = BambuSendMapping::holder_notices(s.result, job, BambuSendMapping::spool_holder_types(&p.obj));
        REQUIRE(notices.size() == 1);
        CHECK(notices[0].kind == BambuSendMapping::HolderNotice::OtherMaterial);
        CHECK(notices[0].holder == 255);
        CHECK(notices[0].filaments == std::vector<int>{ 1 });
        CHECK(notices[0].held_type == "PLA");
        CHECK(notices[0].sliced_type == "PETG");
    }
}

TEST_CASE("two filaments on one nozzle share its spool holder, and that is said", "[SpoolHolderMapping]")
{
    TwoExtruders                    p;
    const std::vector<FilamentInfo> job { filament(0, "PLA", "#FFFFFFFF"), filament(1, "PLA", "#C12E1FFF") };
    const Sent                      s = without_ams(p.obj, job, { 1, 1 }, 2);
    CHECK(s.complete);
    CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":254,"slot_id":0},{"ams_id":254,"slot_id":0}])"));
    const auto notices = BambuSendMapping::holder_notices(s.result, job, {});
    REQUIRE(notices.size() == 1);
    CHECK(notices[0].kind == BambuSendMapping::HolderNotice::SharedHolder);
    CHECK(notices[0].holder == 254);
    CHECK(notices[0].filaments == std::vector<int>{ 0, 1 });

    // With another material on that holder each filament gets a sentence of its own.
    const auto both = BambuSendMapping::holder_notices(s.result, job, { { 254, "PETG" } });
    REQUIRE(both.size() == 3);
    CHECK(both[1].kind == BambuSendMapping::HolderNotice::OtherMaterial);
    CHECK(both[1].filaments == std::vector<int>{ 0 });
    CHECK(both[2].filaments == std::vector<int>{ 1 });

    // The same material and colour twice: one spool prints both, nothing is lost.
    const std::vector<FilamentInfo> twice { filament(0, "PLA", "#FFFFFFFF"), filament(1, "PLA", "#FFFFFFFF") };
    CHECK(BambuSendMapping::holder_notices(without_ams(p.obj, twice, { 1, 1 }, 2).result, twice, {}).empty());
}

TEST_CASE("printers with one spool holder, and jobs that do not say their nozzle, go without a mapping as before", "[SpoolHolderMapping]")
{
    const std::vector<FilamentInfo> job { filament(0, "PLA", "#FFFFFFFF"), filament(1, "PLA", "#C12E1FFF") };
    TwoExtruders                    two;
    CHECK(BambuSendMapping::spool_holders_feed_nozzles(&two.obj, job, { 1, 2 }));
    CHECK_FALSE(BambuSendMapping::spool_holders_feed_nozzles(&two.obj, job, {}));
    CHECK_FALSE(BambuSendMapping::spool_holders_feed_nozzles(&two.obj, job, { 1 }));
    CHECK_FALSE(BambuSendMapping::spool_holders_feed_nozzles(&two.obj, {}, { 1, 2 }));

    MachineObject x1c { nullptr, "fake-x1c", "FAKEX1C0001", "127.0.0.1" };
    x1c.printer_type                     = "BL-P001";
    x1c.m_extder_data.total_extder_count = 1;
    x1c.vir_slots                        = { AmsTray("254") };
    CHECK_FALSE(BambuSendMapping::spool_holders_feed_nozzles(&x1c, job, {}));
    std::vector<FilamentInfo> result { job[0] };
    BambuSendMapping::map_to_spool_holders(&x1c, job, {}, {}, result);
    CHECK(result.empty());

    // The phone's reprint on it: the first filament's colour and material, nothing else.
    const BambuReprint::Evaluation ev = evaluate_on(x1c, archived("x1c_two_colour.gcode.3mf"), {});
    REQUIRE(ev.status == 200);
    CHECK_FALSE(ev.spool_holders);
    CHECK(ev.ams_mapping.empty());
    CHECK(ev.ams_mapping2.empty());
    CHECK(json::parse(ev.ams_mapping_info) == json::parse(R"([{"sourceColor":"FFFFFFFF","filamentType":"PLA"}])"));
    CHECK(ev.preview["warnings"].dump().find("feeds every filament from the external spool") != std::string::npos);
}

TEST_CASE("the phone's reprint without the AMS names the holders and says what does not fit", "[SpoolHolderMapping][BambuReprint]")
{
    // White PLA on the left, black PETG and red PLA on the right; the project's third filament is unused.
    const BambuReprint::Job job = archived("h2d_two_sided.gcode.3mf");
    REQUIRE(job.error.empty());
    TwoExtruders          p;
    BambuReprint::Request req;
    SECTION("the printer has no AMS") {}
    SECTION("the AMS is switched off for the job")
    {
        p.add_ams();
        req.use_ams = 0;
        req.mapping = "0:0-0"; // slots chosen before the AMS was switched off
    }
    put_spool(p.obj, "254", "PLA", "FFFFFFFF");
    put_spool(p.obj, "255", "PETG", "000000FF");

    const BambuReprint::Evaluation ev = evaluate_on(p.obj, job, req);
    REQUIRE(ev.status == 200);
    CHECK(ev.can_send);
    CHECK_FALSE(ev.use_ams);
    CHECK_FALSE(ev.holders_use_ams);
    CHECK(json::parse(ev.ams_mapping) == json::parse("[-1, -1, -1, -1]"));
    CHECK(json::parse(ev.ams_mapping2) == json::parse(R"([{"ams_id":254,"slot_id":0},{"ams_id":255,"slot_id":0},
                                                         {"ams_id":255,"slot_id":255},{"ams_id":255,"slot_id":0}])"));
    const json info = json::parse(ev.ams_mapping_info);
    REQUIRE(info.size() == 4);
    CHECK(info[0]["nozzleId"] == 1);
    CHECK(info[1]["nozzleId"] == 0);
    CHECK(info[2]["ams"] == -1);
    CHECK(info[3]["ams"] == 255);
    CHECK(ev.nozzle_mapping_request.empty()); // no nozzle rack

    const std::string warnings = ev.preview["warnings"].dump();
    CHECK(warnings.find("Filaments 2, 4 all print from spool holder Ext-R") != std::string::npos);
    CHECK(warnings.find("has PETG on spool holder Ext-R, but filament 4 was sliced as PLA") != std::string::npos);
    CHECK(warnings.find("feeds every filament from the external spool") == std::string::npos);
}

TEST_CASE("an H2C job without the AMS asks for its nozzle mapping with the holders in it", "[SpoolHolderMapping][BambuReprint]")
{
    const BambuReprint::Job job = archived("h2c_rack.gcode.3mf"); // filament 1 left, 2 and 3 right
    REQUIRE(job.error.empty());
    TwoExtruders                   p;
    const BambuReprint::Evaluation ev = evaluate_on(p.obj, job, {});
    REQUIRE(ev.status == 200);
    CHECK(ev.can_send);
    REQUIRE_FALSE(ev.nozzle_mapping_request.empty());
    const json table = json::parse(ev.nozzle_mapping_request)["print"]["ams_mapping"];
    REQUIRE(table.size() == 33);
    CHECK(table[0] == 0xFFFF);
    CHECK(table[1] == (254 << 8));
    CHECK(table[2] == (255 << 8));
    CHECK(table[3] == (255 << 8));
}

TEST_CASE("a nozzle rack without its AMS: filaments are matched to the holders that feed a nozzle", "[SpoolHolderMapping]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000021", "127.0.0.1" };
    read_h3c(obj, false);
    REQUIRE_FALSE(obj.has_ams());
    REQUIRE(obj.is_rack_printer());
    REQUIRE(obj.rack_bound_slots().size() == 9);
    const std::vector<FilamentInfo> job { filament(0, "PLA", "#000000FF"), filament(1, "PLA", "#00AE42FF") };

    SECTION("both materials are set on a holder")
    {
        put_spool(obj, "255", "PLA", "000000FF");
        put_spool(obj, "253", "PLA", "00AE42FF");
        const Sent s = without_ams(obj, job, {}, 2);
        CHECK(s.complete);
        // Holder 255 goes out as -1 in the tray list, the rack's other holders by their id.
        CHECK(json::parse(s.v0) == json::parse("[-1, 253]"));
        CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":255,"slot_id":0},{"ams_id":253,"slot_id":0}])"));
        CHECK(json::parse(s.info)[1]["ams"] == 253);
        CHECK_FALSE(BambuSendMapping::spool_holders_use_ams(obj.has_ams(), s.result));
    }
    SECTION("no holder has the material: the filament stays unmapped instead of being guessed")
    {
        put_spool(obj, "253", "PETG", "00AE42FF");
        const Sent s = without_ams(obj, job, {}, 2);
        CHECK_FALSE(s.complete);
        REQUIRE(s.result.size() == 2);
        CHECK(s.result[0].tray_id == -1);
        CHECK(s.result[1].tray_id == -1);
        CHECK(s.v0.empty());
    }
}

TEST_CASE("a nozzle rack with its AMS switched off maps to holders only", "[SpoolHolderMapping]")
{
    MachineObject obj { nullptr, "fake-h3c", "FAKEN100000022", "127.0.0.1" };
    read_h3c(obj, true); // AMS 3H slot 1 holds black PLA, the job's very filament
    REQUIRE(obj.has_ams());
    put_spool(obj, "253", "PLA", "000000FF");
    const Sent s = without_ams(obj, { filament(0, "PLA", "#000000FF") }, {}, 1);
    CHECK(s.complete);
    CHECK(json::parse(s.v0) == json::parse("[253]"));
    CHECK(json::parse(s.v1) == json::parse(R"([{"ams_id":253,"slot_id":0}])"));
    // Bambu Studio's rule: with an AMS attached, a rack holder other than 254 / 255 counts as one.
    CHECK(BambuSendMapping::spool_holders_use_ams(obj.has_ams(), s.result));
}
