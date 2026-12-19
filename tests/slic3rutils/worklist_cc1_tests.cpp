#include <catch2/catch.hpp>

#include "slic3r/Utils/ElegooCanvas.hpp"
#include "slic3r/Utils/ElegooSdcp.hpp"
#include "slic3r/Utils/WorkListAuto.hpp"
#include "slic3r/Utils/WorkListDispatch.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// Work List PR 8 (tests/design_work_list_queue.md, section 10 row 8; D9, D12, D14): the Elegoo
// Centauri Carbon 1 and automatic starts. The finding: a CC1 can never pass every automatic-start
// check - its SDCP status names no nozzle diameter, and a CANVAS tray is not a slot-by-slot verified
// mapping (without a CANVAS it reports no filament at all) - so it stays manual. These cases pin
// that down from the row the hub really builds (Sdcp::fill_row), through the scheduler and the
// store, and cover the CC1's start timeout: a send in doubt is Unknown, its lane pauses, and nothing
// is sent again. Time is passed in; nothing sleeps; no printer, no network, no data dir.

namespace {

constexpr Time NOW = 1800000000;
const char* const CC1 = "ph:wlcc1";

// An idle CC1 (CurrentStatus 0, PrintInfo.Status 0), shaped like the hub's mock and the owner's capture.
const char* const IDLE = R"({
  "Status": {
    "CurrentStatus": [0], "PreviousStatus": 0,
    "TempOfNozzle": 26.0, "TempTargetNozzle": 0, "TempOfHotbed": 24.0, "TempTargetHotbed": 0,
    "TempOfBox": 25.0, "TempTargetBox": 0, "CurrenCoord": "0.00,0.00,0.00",
    "CurrentFanSpeed": {"ModelFan": 0, "AuxiliaryFan": 0, "BoxFan": 0}, "ZOffset": 0.0,
    "LightStatus": {"SecondLight": 1, "RgbLight": [255, 255, 255]}, "TimeLapseStatus": 0, "AmsConnectStatus": %AMS%,
    "PrintInfo": {"Status": 0, "CurrentLayer": 0, "TotalLayer": 0, "CurrentTicks": 0, "TotalTicks": 0,
                  "Progress": 0, "Filename": "", "ErrorNumber": 0, "TaskId": "", "PrintSpeedPct": 100}
  },
  "MainboardID": "MOCKBOARD00000001", "TimeStamp": 1760000000, "Topic": "sdcp/status/MOCKBOARD00000001"
})";

// Cmd 324's payload: tray 0 green ELEGOO PLA, 1 and 2 empty, 3 red PLA in the toolhead.
const char* const CANVAS = R"({"Id":"","Data":{"Cmd":324,"Data":{"Ack":0,"active_canvas_id":0,"active_tray_id":3,"auto_refill":0,
  "canvas_list":[{"canvas_id":0,"connected":1,"tray_list":[
   {"tray_id":0,"brand":"ELEGOO","filament_type":"PLA","filament_name":"ELEGOO PLA","filament_code":"0x0001","filament_color":"#1E7A3C","status":1},
   {"tray_id":1,"brand":"","filament_type":"","filament_name":"","filament_code":"0x00000","filament_color":"","status":0},
   {"tray_id":2,"brand":"","filament_type":"","filament_name":"","filament_code":"0x00000","filament_color":"","status":0},
   {"tray_id":3,"brand":"ELEGOO","filament_type":"PLA","filament_name":"ELEGOO PLA","filament_code":"0x0001","filament_color":"#D02A2A","status":2}]}]},
  "RequestID":"abc","MainboardID":"MOCKBOARD00000001","TimeStamp":1760000000},"Topic":"sdcp/response/MOCKBOARD00000001"})";

// The row the hub builds for a CC1: list_hosts' fields (RemoteSend), then describe_hosts with a live
// SDCP connection (Sdcp::fill_row, watched, status_at now).
json cc1_row(bool canvas = true, Time at = NOW - 2)
{
    std::string frame = IDLE;
    frame.replace(frame.find("%AMS%"), 5, canvas ? "1" : "0");
    Sdcp::Snapshot snap;
    snap.exists = snap.connected = snap.ever_connected = true;
    Sdcp::read_frame(frame, snap.status, snap.attrs);
    if (canvas) {
        std::string err;
        snap.has_canvas = canvas_parse_payload(CANVAS, snap.canvas, err);
        REQUIRE(snap.has_canvas);
    }
    json row = { { "id", CC1 },        { "kind", "printhost" }, { "name", "E2E CC1" }, { "alias", "E2E CC1" },
                 { "host_type", "elegoolink" }, { "device_id", "wlcc1" }, { "model_key", "Elegoo Centauri Carbon" },
                 { "model", "Elegoo Centauri Carbon" }, { "online", true }, { "status", "unknown" }, { "stale", false } };
    Sdcp::fill_row(snap, "127.0.0.150", row);
    row["watched"]   = snap.connected && row.contains("print_status");
    row["status_at"] = at;
    return row;
}

Job cc1_job(const std::string& id, const std::string& colour = "#1E7A3C")
{
    Job j;
    j.id             = id;
    j.title          = "Part " + id;
    j.created        = NOW - 600;
    j.model          = "Elegoo Centauri Carbon";
    j.nozzles        = { 0.4 };
    j.filaments      = { Filament{ 0, "PLA", colour, 5 } };
    j.target_printer = CC1;
    j.auto_start     = true;
    j.payload_name   = "part_" + id + ".gcode";
    return j;
}

Context running(Time now = NOW)
{
    Context c;
    c.now           = now;
    c.paused        = false;
    c.minute_of_day = 12 * 60;
    return c;
}

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-cc1-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string store() const { return (path / "worklist").string(); }
    std::string write(const std::string& name, const std::string& data) const
    {
        const fs::path p = path / name;
        fs::create_directories(p.parent_path());
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << data;
        return p.string();
    }
};

long long rev_of(const Store& s) { return s.snapshot().rev; }

json add_cc1(long long rev, const std::string& file, const std::string& start = "manual")
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job",
                   { { "title", "Bracket" },
                     { "sliced_for", { { "printer_model", "Elegoo Centauri Carbon" }, { "nozzles", { 0.4 } } } },
                     { "filaments", { { { "index", 0 }, { "type", "PLA" }, { "colour", "#1E7A3C" }, { "grams", 4.0 } } } },
                     { "target", { { "printer", CC1 } } },
                     { "start", start } } } };
}

} // namespace

// ---- what a CC1 row can tell ------------------------------------------------------------------------------

TEST_CASE("work list CC1: the hub's SDCP row names no nozzle diameter and no verifiable slots", "[WorkList]")
{
    for (const bool canvas : { true, false }) {
        DYNAMIC_SECTION((canvas ? "with a CANVAS" : "without a CANVAS"))
        {
            const json    row = cc1_row(canvas);
            const Printer p   = printer_from_row(row, NOW);
            REQUIRE(p.id == CC1);
            CHECK(p.kind == "printhost");
            CHECK(p.host_type == "elegoolink");
            CHECK(p.online);
            CHECK(p.watched);
            CHECK(p.state == "idle");
            // The nozzle: a temperature and a target, never a diameter.
            REQUIRE(row.contains("nozzles"));
            CHECK_FALSE(row["nozzles"][0].contains("diameter"));
            CHECK(p.nozzles.empty());

            const Loaded loaded = loaded_from_row(row);
            const Report r      = check_job(cc1_job("j1"), p, loaded, "E2E CC1");
            CHECK(r.nozzle == Check::NotChecked);
            if (canvas) {
                // The trays are read (a person's Start can check the type), but they are CANVAS
                // positions, not a slot-by-slot verified mapping the automatic send could carry.
                CHECK(loaded.known);
                CHECK(loaded.kind == "canvas");
            } else {
                CHECK_FALSE(loaded.known);
                CHECK(r.filament == Check::NotChecked);
            }
            CHECK(verified_mapping(r, loaded).empty());
        }
    }
}

// ---- the rollout gate and the checks behind it --------------------------------------------------------------

TEST_CASE("work list CC1: stays manual; the reason is said in words", "[WorkList]")
{
    const Printer p = printer_from_row(cc1_row(), NOW);
    CHECK_FALSE(auto_rollout(p));
    CHECK(capability(p).can_send); // a person's Start still works (PR 5)
    const std::string why = manual_only_reason(p);
    CHECK(why.find("nozzle") != std::string::npos);
    CHECK(why.find("by hand") != std::string::npos);
    // Printers that do start by themselves have no reason.
    Printer u1;
    u1.id   = "sm:U1-0001";
    u1.kind = "snapmaker";
    CHECK(manual_only_reason(u1).empty());

    // The page's lane: the switch is dimmed with that reason.
    const json rows = WorkListPage::page_rows(json::array({ cc1_row() }), NOW);
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["can_auto"] == false);
    CHECK(rows[0]["can_send"] == true);
    CHECK(rows[0]["auto_why"] == why);
}

TEST_CASE("work list CC1: every switch on, plate confirmed, idle and fresh - still no automatic start", "[WorkList]")
{
    const json row = cc1_row();
    Document   d;
    d.paused = false;
    d.jobs   = { cc1_job("a1"), cc1_job("a2", "#D02A2A") };
    Rule rule;
    rule.auto_start = true; // as if a rule were on (the route refuses to set it; see the store case)
    d.rules[CC1]    = rule;
    d.tokens[CC1]   = make_token(printer_from_row(row, NOW - 50), "desktop", NOW - 50);
    std::vector<PrinterView> views = { printer_view(row, NOW, NOW - 3600) };

    const AutoPlan plan = plan_auto(d, views, running());
    CHECK_FALSE(plan.has_pick);
    REQUIRE(plan.waits.count("a1"));
    CHECK(plan.waits.at("a1").reason == Block::ManualOnly);
    CHECK(plan.waits.at("a1").printer == CC1);

    // Defence in depth: were the rollout gate ever opened for this printer, the checks themselves
    // would still refuse - the nozzle cannot be checked on any CC1 row.
    Printer opened = printer_from_row(row, NOW);
    opened.kind    = "snapmaker"; // the only way past auto_rollout in this version
    const Report   r = check_job(d.jobs[0], opened, loaded_from_row(row), "E2E CC1");
    const PlateToken tok = make_token(opened, "desktop", NOW - 10);
    const Decision dec = decide(d.jobs[0], opened, rule, &tok, r.compat(), running(), Trigger::Auto);
    CHECK_FALSE(dec.start);
    CHECK(dec.reason == Block::NozzleNotChecked);

    // A person's Start is what the CC1 has: the same scene, Manual.
    const Printer   real = printer_from_row(row, NOW);
    const PlateToken tok2 = make_token(real, "desktop", NOW - 10);
    CHECK(decide(d.jobs[0], real, rule, &tok2, check_job(d.jobs[0], real, loaded_from_row(row), "E2E CC1").compat(), running(),
                 Trigger::Manual)
              .start);
}

// ---- the store: the switch, ticks, and a send in doubt ---------------------------------------------------------

TEST_CASE("work list CC1 store: the switch is refused, a persisted rule starts nothing", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW - 100);
    const std::string file = t.write("Bracket.gcode", "G28\n");
    const Reply a = s.add(add_cc1(0, file, "auto"), cc1_row(true, NOW - 102), "desktop", NOW - 100);
    REQUIRE(a.status == 200);
    const std::string id = a.body.value("id", std::string());
    REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);

    const Reply r = s.set_rule(CC1, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, cc1_row(), "desktop", NOW);
    CHECK(r.status == 409);
    CHECK(r.body["code"] == "manual_only");
    CHECK(r.body["error"].get<std::string>().find("nozzle") != std::string::npos);
    CHECK_FALSE((s.snapshot().rules.count(CC1) && s.snapshot().rules.at(CC1).auto_start));

    // A rule written on by hand into worklist.json (or by a later version): the tick still starts nothing.
    {
        Document d = s.snapshot();
        d.rules[CC1].auto_start = true;
        t.write("worklist/worklist.json", document_to_json(d).dump());
    }
    Store s2(t.store());
    s2.load(NOW);
    REQUIRE(s2.snapshot().rules.at(CC1).auto_start);
    REQUIRE(s2.plate_clear(CC1, cc1_row(true, NOW - 1), "desktop", NOW).status == 200);
    for (Time now = NOW + 10; now < NOW + 200; now += 10) {
        const json row = cc1_row(true, now - 2);
        s2.observe_printers(json::array({ row }), now);
        const Store::AutoTick tk = s2.auto_tick(json::array({ row }), true, now, 12 * 60);
        CHECK(tk.ticket.empty());
    }
    CHECK(s2.snapshot().jobs.at(0).state != State::Sending);
    CHECK(s2.list(NOW + 200).body["jobs"][0]["auto_wait"]["reason"] == "manual_only");
    (void) id;
}

TEST_CASE("work list CC1 store: a start that timed out after the upload is Unknown, pauses the lane, never re-sent", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW - 100);
    const std::string file = t.write("Bracket.gcode", "G28\n");
    const std::string id   = s.add(add_cc1(0, file), cc1_row(true, NOW - 102), "desktop", NOW - 100).body.value("id", std::string());
    REQUIRE_FALSE(id.empty());

    // A person's Start (the confirm sheet's CANVAS mapping), redeemed by a window.
    json body = { { "rev", rev_of(s) }, { "confirm", true }, { "plate_clear", true }, { "mapping", "0:0" } };
    const Reply st = s.start(id, body, cc1_row(true, NOW - 2), true, NOW);
    REQUIRE(st.status == 200);
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
    // ElegooLink: the upload went in, Cmd 128 got no answer in 30 s -> the executor says "lost".
    json res = { { "kind", "printhost" }, { "start_in_doubt", true } };
    REQUIRE(WorkListDispatch::send_in_doubt(res, "printhost", 97));
    REQUIRE(WorkListDispatch::outcome_word(false, false, true) == "lost");
    const Reply o = s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "lost" }, { "error", "Start print timeout" } }, NOW + 40);
    REQUIRE(o.status == 200);
    CHECK(o.body["state"] == "unknown");
    CHECK(s.snapshot().jobs.at(0).state == State::Unknown);
    CHECK(s.snapshot().rules.at(CC1).lane_paused);
    const std::vector<json> notes = s.take_notices();
    REQUIRE(notes.size() == 1);
    CHECK(notes[0]["code"] == "worklist_unknown");

    // Nothing is sent again by itself: the job is not waiting, and a dispatch is not running.
    CHECK_FALSE(s.dispatch_running(NOW + 41));
    const Store::AutoTick tk = s.auto_tick(json::array({ cc1_row(true, NOW + 48) }), true, NOW + 50, 12 * 60);
    CHECK(tk.ticket.empty());

    // A second job for the CC1: a person's Start is refused while the lane is paused.
    const std::string id2 = s.add(add_cc1(rev_of(s), file), cc1_row(true, NOW + 58), "desktop", NOW + 60).body.value("id", std::string());
    REQUIRE_FALSE(id2.empty());
    body["rev"]      = rev_of(s);
    const Reply st2  = s.start(id2, body, cc1_row(true, NOW + 68), true, NOW + 70);
    CHECK(st2.status == 409);
    CHECK(st2.body["code"] == "lane_paused");

    // Queued again, it still waits for the lane; after a person resumed it, one Start goes out.
    REQUIRE(s.requeue(id, json{ { "rev", rev_of(s) } }).status == 200);
    body["rev"] = rev_of(s);
    CHECK(s.start(id, body, cc1_row(true, NOW + 78), true, NOW + 80).body["code"] == "lane_paused");
    REQUIRE(s.resume_lane(CC1, json{ { "rev", rev_of(s) } }, "desktop").status == 200);
    body["rev"] = rev_of(s);
    const Reply st3 = s.start(id, body, cc1_row(true, NOW + 88), true, NOW + 90);
    CHECK(st3.status == 200);
}

TEST_CASE("work list CC1 store: a person's send that got no answer, or was cut by a restart, pauses the lane", "[WorkList]")
{
    SECTION("no word past the send deadline")
    {
        TempDir t;
        Store   s(t.store());
        s.load(NOW - 100);
        const std::string file = t.write("Bracket.gcode", "G28\n");
        const std::string id   = s.add(add_cc1(0, file), cc1_row(true, NOW - 102), "desktop", NOW - 100).body.value("id", std::string());
        const json        body = { { "rev", rev_of(s) }, { "confirm", true }, { "plate_clear", true }, { "mapping", "0:0" } };
        const Reply       st   = s.start(id, body, cc1_row(true, NOW - 2), true, NOW);
        REQUIRE(st.status == 200);
        REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
        CHECK(s.observe_printers(json::array(), NOW + 1 + SEND_DEADLINE_S) == 1);
        CHECK(s.snapshot().jobs.at(0).state == State::Unknown);
        CHECK(s.snapshot().rules.at(CC1).lane_paused);
    }
    SECTION("a hub restart mid-send")
    {
        TempDir        t;
        const fs::path dir  = t.path / "worklist";
        const json     doc  = { { "version", 1 },
                                { "rev", 4 },
                                { "paused", false },
                                { "jobs",
                                  { { { "id", "m1" },
                                      { "target", { { "printer", CC1 } } },
                                      { "state", "sending" },
                                      { "attempt", { { "id", "att1" }, { "printer", CC1 }, { "trigger", "manual" }, { "started_at", NOW - 30 } } } } } } };
        t.write("worklist/worklist.json", doc.dump());
        Store s(dir.string());
        s.load(NOW);
        REQUIRE(s.snapshot().jobs.size() == 1);
        CHECK(s.snapshot().jobs[0].state == State::Unknown);
        REQUIRE(s.snapshot().rules.count(CC1));
        CHECK(s.snapshot().rules.at(CC1).lane_paused);
    }
    SECTION("a refusal before anything left the PC stays Failed and pauses nothing")
    {
        TempDir t;
        Store   s(t.store());
        s.load(NOW - 100);
        const std::string file = t.write("Bracket.gcode", "G28\n");
        const std::string id   = s.add(add_cc1(0, file), cc1_row(true, NOW - 102), "desktop", NOW - 100).body.value("id", std::string());
        const json        body = { { "rev", rev_of(s) }, { "confirm", true }, { "plate_clear", true }, { "mapping", "0:0" } };
        const Reply       st   = s.start(id, body, cc1_row(true, NOW - 2), true, NOW);
        REQUIRE(st.status == 200);
        REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
        REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "failed" }, { "error", "the CANVAS guard refused" } }, NOW + 3)
                    .status == 200);
        CHECK(s.snapshot().jobs.at(0).state == State::Failed);
        CHECK_FALSE((s.snapshot().rules.count(CC1) && s.snapshot().rules.at(CC1).lane_paused));
    }
}

// ---- the executor's word ------------------------------------------------------------------------------------

TEST_CASE("work list dispatch: which failed sends leave the printer in doubt", "[WorkList]")
{
    using WorkListDispatch::send_in_doubt;
    // Nothing transferred: a guard refused (QIDI Box, CANVAS), the host could not be reached.
    CHECK_FALSE(send_in_doubt(json::object(), "printhost", 1));
    CHECK_FALSE(send_in_doubt(json{ { "canvas_guard", true } }, "printhost", 1));
    CHECK_FALSE(send_in_doubt(json(), "printhost", 0));
    CHECK_FALSE(send_in_doubt(json{ { "start_in_doubt", false } }, "printhost", 50));
    CHECK_FALSE(send_in_doubt(json{ { "uploaded", "yes" } }, "printhost", 50)); // not a boolean: no fact either way
    // The file is on the printer (a two-step start failed), or a reused file was started.
    CHECK(send_in_doubt(json{ { "uploaded", true } }, "printhost", 97));
    CHECK(send_in_doubt(json{ { "reused_file", true } }, "snapmaker", 90));
    // One-step upload-and-start (the CC1): bytes went out, then it failed - a start timeout among them.
    CHECK(send_in_doubt(json{ { "start_in_doubt", true } }, "printhost", 95));
    // Bambu: past 5 % of its one opaque step.
    CHECK_FALSE(send_in_doubt(json::object(), "bambu", 5));
    CHECK(send_in_doubt(json::object(), "bambu", 6));
    CHECK_FALSE(send_in_doubt(json::object(), "printhost", 60)); // a progress number alone says nothing off Bambu
}
