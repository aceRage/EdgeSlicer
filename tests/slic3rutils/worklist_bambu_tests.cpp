#include <catch2/catch.hpp>

#include "slic3r/GUI/BambuReprint.hpp"
#include "slic3r/Utils/WorkListAuto.hpp"
#include "slic3r/Utils/WorkListDispatch.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <functional>
#include <string>
#include <vector>

using namespace Slic3r::WorkList;
namespace BR = Slic3r::GUI::BambuReprint;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// Work List PR 8b (tests/design_work_list_queue.md, section 10 row 8; 4.1-4.5, 5, 9; D2, D9, D11,
// D12): automatic starts for Bambu Lab printers in LAN-only mode. Only the cases every check can be
// made for start by themselves: one extruder, no nozzle rack, an AMS that maps slots, the access
// code entered, storage usable, a full report on the current session, and the window whose live
// session the row is has the printer selected. Everything else stays manual with its reason in
// words. The executor's last check (BambuReprint::auto_start_refusal) is tested on the X1 Carbon,
// H2D and H2C fixtures of the reprint tests. Time is passed in; no printer, no network, no data dir
// beyond a temp folder.

namespace {

constexpr Time    NOW   = 1800000000;
const char* const X1C   = "01P00A000000001";
const char* const MODEL = "Bambu Lab X1 Carbon";
constexpr long    PID   = 4242;

// The row the hub keeps for an idle X1 Carbon in LAN-only mode, as RemoteAccess::api_printers builds
// it (describe_bambu's send fields, PR 8b's extruder_count / nozzle_rack / full_report /
// device_busy) and the hub's printers_json adds (instance, stale). AMS 1: white PLA, black PETG, an
// empty slot; the external spool holds red PLA.
json x1c_row(Time at = NOW - 2)
{
    return json{ { "id", X1C },
                 { "kind", "bambu" },
                 { "name", "Workshop X1C" },
                 { "model", "BL-P001" },
                 { "model_key", MODEL },
                 { "online", true },
                 { "connected", true },
                 { "status", "IDLE" },
                 { "status_source", "report" },
                 { "watched", true },
                 { "status_at", at },
                 { "task", "" },
                 { "lan_mode", true },
                 { "access_code_set", true },
                 { "sdcard", true },
                 { "has_ams", true },
                 { "ams_mapping", true },
                 { "extruder_count", 1 },
                 { "nozzle_rack", false },
                 { "full_report", true },
                 { "nozzle_type_known", true },
                 { "device_busy", false },
                 { "selected", true },
                 { "instance", PID },
                 { "stale", false },
                 { "nozzle_diameters", { 0.4 } },
                 { "nozzle_order", "extruder" },
                 { "ams",
                   { { { "id", "0" },
                       { "trays",
                         { { { "id", "0" }, { "exists", true }, { "type", "PLA" }, { "color", "FFFFFFFF" } },
                           { { "id", "1" }, { "exists", true }, { "type", "PETG" }, { "color", "000000FF" } },
                           { { "id", "2" }, { "exists", false } } } } } } },
                 { "ext_spools", { { { "ams_id", "254" }, { "exists", true }, { "type", "PLA" }, { "color", "FF0000FF" } } } } };
}

// An H2D: two extruders, both 0.4, an AMS each side.
json h2d_row()
{
    json r                = x1c_row();
    r["id"]               = "0948AD000000001";
    r["model"]            = "O1D";
    r["model_key"]        = "Bambu Lab H2D";
    r["extruder_count"]   = 2;
    r["nozzle_diameters"] = { 0.4, 0.4 };
    r["nozzle_order"]     = "any";
    r["ams"][0]["side"]   = "R";
    return r;
}

Job x1c_job(const std::string& id, const std::string& type = "PLA", const std::string& colour = "#FFFFFF")
{
    Job j;
    j.id             = id;
    j.title          = "Part " + id;
    j.created        = NOW - 600;
    j.model          = MODEL;
    j.nozzles        = { 0.4 };
    j.filaments      = { Filament{ 0, type, colour, 5 } };
    j.target_printer = X1C;
    j.auto_start     = true;
    j.payload_name   = "part_" + id + ".gcode.3mf";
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

// Armed: the list running, the switch on, the plate confirmed on the row as it is.
Document armed(const std::vector<Job>& jobs, const json& row)
{
    Document d;
    d.paused = false;
    d.jobs   = jobs;
    Rule rule;
    rule.auto_start           = true;
    const std::string id      = row.value("id", std::string());
    d.rules[id]               = rule;
    d.tokens[id]              = make_token(printer_from_row(row, NOW - 20), "desktop", NOW - 20);
    return d;
}

AutoPlan plan(const Document& d, const json& row) { return plan_auto(d, { printer_view(row, NOW, NOW - 3600) }, running()); }

Block wait_of(const AutoPlan& p, const std::string& job)
{
    const auto it = p.waits.find(job);
    return it == p.waits.end() ? Block::None : it->second.reason;
}

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-bambu-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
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

json add_x1c(long long rev, const std::string& file, const std::string& start = "auto")
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job",
                   { { "title", "Bracket" },
                     { "sliced_for", { { "printer_model", MODEL }, { "nozzles", { 0.4 } } } },
                     { "filaments", { { { "index", 0 }, { "type", "PLA" }, { "colour", "#FFFFFF" }, { "grams", 4.0 } } } },
                     { "target", { { "printer", X1C } } },
                     { "start", start } } } };
}

} // namespace

// ---- which Bambu printers may start by themselves ------------------------------------------------------------

TEST_CASE("work list Bambu: only a one-extruder LAN-only printer with an AMS is in the rollout", "[WorkList]")
{
    const Printer lan = printer_from_row(x1c_row(), NOW);
    REQUIRE(lan.kind == "bambu");
    CHECK(lan.bambu_lan_mode);
    CHECK(lan.bambu_access_code);
    CHECK(lan.bambu_storage);
    CHECK(lan.bambu_extruders == 1);
    CHECK(lan.bambu_nozzle_rack_known);
    CHECK_FALSE(lan.bambu_nozzle_rack);
    CHECK(lan.bambu_full_report);
    CHECK(lan.bambu_nozzle_type_known);
    CHECK(lan.bambu_selected_by_executor);
    CHECK(capability(lan).can_auto);
    CHECK(auto_rollout(lan));
    CHECK(manual_only_reason(lan).empty());

    // Each case alone stays manual, with its own reason; a person's Start is still offered where the
    // send itself can run (capability().can_send).
    struct Case
    {
        const char* what;
        std::function<void(json&)> change;
        const char* words;
        bool        can_send;
    };
    const std::vector<Case> cases = {
        { "bound to a Bambu account (cloud), LAN route through code + storage", [](json& r) { r["lan_mode"] = false; }, "Bambu account", true },
        { "bound to a Bambu account, no LAN route", [](json& r) { r["lan_mode"] = false; r["access_code_set"] = false; }, "Bambu account", false },
        { "no access code entered", [](json& r) { r["access_code_set"] = false; }, "access code", true },
        { "extruders not reported yet", [](json& r) { r["extruder_count"] = 0; }, "not reported its nozzles", true },
        { "nozzle rack not reported", [](json& r) { r.erase("nozzle_rack"); }, "not reported its nozzles", true },
        { "H2C nozzle rack", [](json& r) { r["nozzle_rack"] = true; r["extruder_count"] = 2; }, "rack", true },
        { "H2D two extruders", [](json& r) { r["extruder_count"] = 2; }, "two-nozzle", true },
        { "nozzle type not reported", [](json& r) { r["nozzle_type_known"] = false; }, "nozzle type", true },
        { "an older row without the nozzle type", [](json& r) { r.erase("nozzle_type_known"); }, "nozzle type", true },
        { "no AMS", [](json& r) { r["has_ams"] = false; }, "no AMS", true },
        { "AMS mapping not supported", [](json& r) { r["ams_mapping"] = false; }, "no AMS", true },
        { "no usable storage", [](json& r) { r["sdcard"] = false; }, "storage", true },
    };
    for (const Case& c : cases) {
        DYNAMIC_SECTION(c.what)
        {
            json row = x1c_row();
            c.change(row);
            const Printer p = printer_from_row(row, NOW);
            CHECK_FALSE(auto_rollout(p));
            const std::string why = manual_only_reason(p);
            CHECK(why.find(c.words) != std::string::npos);
            CHECK(capability(p).can_send == c.can_send);
            // decide() says ManualOnly, every switch on, everything else fine.
            const Document d = armed({ x1c_job("m1") }, row);
            CHECK(wait_of(plan(d, row), "m1") == Block::ManualOnly);
        }
    }
}

TEST_CASE("work list Bambu: the row's busy states, selection and full report", "[WorkList]")
{
    SECTION("updating, calibrating or loading filament reads busy, and no plate can be confirmed")
    {
        json row          = x1c_row();
        row["device_busy"] = true;
        const Printer p   = printer_from_row(row, NOW);
        CHECK(p.state == "preparing");
        CHECK(state_busy(p.state));
        CHECK_FALSE(can_confirm_plate(p));
    }
    SECTION("selected without a window behind the row is not selected by an executor")
    {
        json row = x1c_row();
        row.erase("instance");
        CHECK_FALSE(printer_from_row(row, NOW).bambu_selected_by_executor);
        row["instance"] = 0;
        CHECK_FALSE(printer_from_row(row, NOW).bambu_selected_by_executor);
        row["instance"] = PID;
        row["selected"] = false;
        CHECK_FALSE(printer_from_row(row, NOW).bambu_selected_by_executor);
    }
    SECTION("a row that says no full report has come in lists no slots")
    {
        json row           = x1c_row();
        row["full_report"] = false;
        CHECK_FALSE(loaded_from_row(row).known);
        row.erase("full_report"); // an older row: what it lists is read as before (manual checks only)
        CHECK(loaded_from_row(row).known);
        CHECK_FALSE(printer_from_row(row, NOW).bambu_full_report);
    }
    SECTION("the block's name and words")
    {
        CHECK(std::string(block_name(Block::NotSelected)) == "not_selected");
        CHECK(block_from_name("not_selected") == Block::NotSelected);
        CHECK_FALSE(block_passable(Block::NotSelected));
        CHECK(reason_notifies(Block::NotSelected));
        CHECK(wait_text(Block::NotSelected, "Workshop X1C").find("selected printer") != std::string::npos);
    }
}

// ---- the scheduler ------------------------------------------------------------------------------------------

TEST_CASE("work list Bambu: an armed LAN X1C is picked with the AMS slots the check verified", "[WorkList]")
{
    const json row = x1c_row();
    SECTION("automatic mapping")
    {
        const AutoPlan p = plan(armed({ x1c_job("a1"), x1c_job("a2", "PETG", "#000000") }, row), row);
        REQUIRE(p.has_pick);
        CHECK(p.pick.job_id == "a1");
        CHECK(p.pick.printer == X1C);
        CHECK_FALSE(p.pick.overrides.contains("mapping")); // the positional form is not a Bambu mapping
        CHECK(p.pick.overrides["ams_mapping"] == "0:0-0");
        REQUIRE(p.pick.overrides["verified"].is_array());
        REQUIRE(p.pick.overrides["verified"].size() == 1);
        CHECK(p.pick.overrides["verified"][0] == json({ { "index", 0 }, { "wire", "0-0" }, { "type", "PLA" }, { "colour", "#FFFFFF" } }));
        CHECK(wait_of(p, "a2") == Block::PrinterBusy); // the lane is taken by a1 this tick
    }
    SECTION("a fixed AMS mapping is checked slot by slot and sent as checked")
    {
        Job j     = x1c_job("f1", "PETG", "#000000");
        j.mapping = json{ { "kind", "ams" }, { "wire", "0:0-1" } };
        const AutoPlan p = plan(armed({ j }, row), row);
        REQUIRE(p.has_pick);
        CHECK(p.pick.overrides["ams_mapping"] == "0:0-1");
        // ... and a fixed slot that now holds another type is a mismatch.
        j.mapping = json{ { "kind", "ams" }, { "wire", "0:0-0" } };
        CHECK(wait_of(plan(armed({ j }, row), row), "f1") == Block::FilamentMismatch);
    }
    SECTION("two filaments")
    {
        Job j       = x1c_job("t1");
        j.filaments = { Filament{ 0, "PLA", "#FFFFFF", 3 }, Filament{ 1, "PETG", "#000000", 2 } };
        const AutoPlan p = plan(armed({ j }, row), row);
        REQUIRE(p.has_pick);
        CHECK(p.pick.overrides["ams_mapping"] == "0:0-0,1:0-1");
        CHECK(p.pick.overrides["verified"].size() == 2);
    }
}

TEST_CASE("work list Bambu: each automatic-start gate alone holds the job", "[WorkList]")
{
    const json base = x1c_row();
    auto       held = [&](const std::function<void(json&)>& change, const Job& j = x1c_job("g1")) {
        json row = base;
        change(row);
        return wait_of(plan(armed({ j }, base), row), j.id);
    };
    CHECK(held([](json&) {}) == Block::None); // picked: no wait
    CHECK(held([](json& r) { r["selected"] = false; }) == Block::NotSelected);
    CHECK(held([](json& r) { r.erase("instance"); }) == Block::NotSelected);
    CHECK(held([](json& r) { r["full_report"] = false; }) == Block::FilamentNotChecked);
    CHECK(held([](json& r) { r["watched"] = false; }) == Block::StatusUnknown);
    CHECK(held([](json& r) { r["status_source"] = "cloud"; }) == Block::StatusUnknown);
    CHECK(held([](json& r) { r["status_at"] = NOW - 31; }) == Block::StatusUnknown);
    CHECK(held([](json& r) { r["stale"] = true; }) == Block::StatusUnknown);
    CHECK(held([](json& r) { r["online"] = false; }) == Block::PrinterOffline);
    CHECK(held([](json& r) { r["status"] = "RUNNING"; }) == Block::PrinterBusy);
    CHECK(held([](json& r) { r["device_busy"] = true; }) == Block::PrinterBusy);
    CHECK(held([](json& r) { r["print_error"] = { { "code", 1 } }; }) == Block::NeedsAttention);
    // The nozzle: not reported, another diameter, a list that is not one nozzle.
    CHECK(held([](json& r) { r.erase("nozzle_diameters"); }) == Block::NozzleNotChecked);
    CHECK(held([](json& r) { r["nozzle_diameters"] = { 0.6 }; }) == Block::NozzleMismatch);
    {
        Job no_nozzle   = x1c_job("g1");
        no_nozzle.nozzles.clear();
        CHECK(held([](json&) {}, no_nozzle) == Block::NozzleNotChecked);
    }
    // The filament: only the external spool has it, a slot the printer does not identify, another colour.
    CHECK(held([](json&) {}, x1c_job("g1", "PLA", "#FF0000")) == Block::FilamentNotChecked);
    CHECK(held([](json& r) {
              r["ams"][0]["trays"][0]["type"] = "";
              r["ext_spools"]                 = json::array();
          }) == Block::FilamentNotChecked);
    CHECK(held([](json& r) { r["ams"][0]["trays"][0]["color"] = "FFFFFEFF"; }) == Block::FilamentMismatch);
    CHECK(held([](json& r) { r["ams"] = json::array(); }) == Block::FilamentNotChecked);
    // A Bambu row is never picked by the positional "toolheads" path, whatever it lists.
    CHECK(held([](json& r) { r["toolheads"] = { { { "loaded", true }, { "type", "PLA" }, { "color", "#FFFFFF" }, { "nozzle", 0.4 } } }; }) ==
          Block::FilamentNotChecked);
}

TEST_CASE("work list Bambu: an H2D's nozzle set and the gates that keep it manual", "[WorkList]")
{
    const json    row = h2d_row();
    const Printer p   = printer_from_row(row, NOW);
    REQUIRE(p.nozzles.size() == 2);
    CHECK(p.nozzles_unordered);
    // PR 6's set check, as a person's Start sees it: every diameter the file needs is one it has.
    CHECK(nozzle_check({ 0.4, 0.4 }, p.nozzles, true) == Check::Ok);
    CHECK(nozzle_check({ 0.4, 0.6 }, { 0.6, 0.4 }, true) == Check::Ok); // which side is which: not said
    CHECK(nozzle_check({ 0.4, 0.6 }, { 0.4, 0.4 }, true) == Check::Mismatch);
    // Automatic: the H2D is outside the rollout ...
    CHECK_FALSE(auto_rollout(p));
    CHECK(manual_only_reason(p).find("two-nozzle") != std::string::npos);
    Job j     = x1c_job("h1");
    j.model   = "Bambu Lab H2D";
    j.target_printer = p.id;
    j.nozzles = { 0.4, 0.4 };
    CHECK(wait_of(plan(armed({ j }, row), row), "h1") == Block::ManualOnly);
    // ... and were it inside, the set still would not pass: only one nozzle against one is a fact.
    Printer opened         = p;
    opened.bambu_extruders = 1;
    REQUIRE(auto_rollout(opened));
    Rule rule;
    rule.auto_start        = true;
    const PlateToken token = make_token(opened, "desktop", NOW - 10);
    CHECK(decide(j, opened, rule, &token, Compat{ Check::Ok, Check::Ok, Check::Ok }, running(), Trigger::Auto).reason == Block::NozzleNotChecked);
    // A person's Start onto the H2D is what it has.
    CHECK(decide(j, p, rule, &token, Compat{ Check::Ok, Check::NotChecked, Check::Ok }, running(), Trigger::Manual).start);
}

TEST_CASE("work list Bambu: verified AMS slots", "[WorkList]")
{
    const json   row = x1c_row();
    const Loaded l   = loaded_from_row(row);
    REQUIRE(l.kind == "ams");
    auto report = [&](const Job& j) { return check_job(j, printer_from_row(row, NOW), l, "X1C"); };
    CHECK(verified_mapping(report(x1c_job("v1")), l) == "0:0-0");
    CHECK(verified_slots(report(x1c_job("v1")), l).size() == 1);
    // The external spool (254) is never an automatic slot, even when it is the only match.
    CHECK(verified_mapping(report(x1c_job("v2", "PLA", "#FF0000")), l).empty());
    CHECK(verified_slots(report(x1c_job("v2", "PLA", "#FF0000")), l).empty());
    // Colour "ignore": the first PLA slot, still an AMS slot.
    Job ig     = x1c_job("v3", "PLA", "#123456");
    ig.options = json{ { "colour_match", "ignore" } };
    CHECK(verified_mapping(report(ig), l) == "0:0-0");
    // A filament the file lists without saying which ones are used: not checked.
    Job two       = x1c_job("v4");
    two.filaments = { Filament{ 0, "PLA", "#FFFFFF", 0 }, Filament{ 1, "PETG", "#000000", 0 } };
    CHECK(verified_mapping(report(two), l).empty());
}

// ---- the store: switch, tick, ticket ----------------------------------------------------------------------------

TEST_CASE("work list Bambu store: the switch, one start per plate confirmation, only to the window that has it selected", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW - 100);
    const std::string file = t.write("Bracket.gcode.3mf", "PK");
    const Reply       a    = s.add(add_x1c(0, file), x1c_row(NOW - 102), "desktop", NOW - 100);
    REQUIRE(a.status == 200);
    const std::string id = a.body.value("id", std::string());
    REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);

    // A cloud-bound printer: refused in words. The phone: refused.
    {
        json cloud        = x1c_row();
        cloud["lan_mode"] = false;
        const Reply r     = s.set_rule(X1C, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, cloud, "desktop", NOW);
        CHECK(r.status == 409);
        CHECK(r.body["code"] == "manual_only");
        CHECK(r.body["error"].get<std::string>().find("Bambu account") != std::string::npos);
        CHECK(s.set_rule(X1C, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, x1c_row(), "phone", NOW).status == 403);
    }
    REQUIRE(s.set_rule(X1C, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, x1c_row(), "desktop", NOW).status == 200);

    // No plate confirmation: nothing.
    Time now = NOW + 10;
    {
        const json row = x1c_row(now - 2);
        s.observe_printers(json::array({ row }), now);
        CHECK(s.auto_tick(json::array({ row }), true, now, 12 * 60).ticket.empty());
        CHECK(s.list(now).body["jobs"][0]["auto_wait"]["reason"] == "plate_not_cleared");
    }
    // Not the selected printer of the window behind the row: nothing, and it says why.
    REQUIRE(s.plate_clear(X1C, x1c_row(now - 1), "desktop", now).status == 200);
    now += 10;
    {
        json row        = x1c_row(now - 2);
        row["selected"] = false;
        s.observe_printers(json::array({ row }), now);
        CHECK(s.auto_tick(json::array({ row }), true, now, 12 * 60).ticket.empty());
        CHECK(s.list(now).body["jobs"][0]["auto_wait"]["reason"] == "not_selected");
        CHECK_FALSE(s.snapshot().tokens.at(X1C).used);
    }
    // Selected: one ticket, for that window only, with the verified slots.
    now += 10;
    const json row = x1c_row(now - 2);
    s.observe_printers(json::array({ row }), now);
    const Store::AutoTick tk = s.auto_tick(json::array({ row }), true, now, 12 * 60);
    REQUIRE_FALSE(tk.ticket.empty());
    CHECK(tk.job_id == id);
    CHECK(tk.printer == X1C);
    CHECK(tk.only_pid == PID);
    CHECK(s.snapshot().jobs.at(0).state == State::Sending);
    CHECK(s.snapshot().tokens.at(X1C).used);
    const Reply rd = s.redeem(json{ { "ticket", tk.ticket } }, now);
    REQUIRE(rd.status == 200);
    CHECK(rd.body["trigger"] == "auto");
    CHECK(rd.body["overrides"]["ams_mapping"] == "0:0-0");
    CHECK(rd.body["overrides"]["verified"].size() == 1);
    CHECK_FALSE(rd.body["overrides"].contains("accept_warnings"));
    CHECK(rd.body["token_snapshot"]["state"] == "idle");

    // The executor's refusal (BambuReprint::auto_start_refusal, a denied dialog): Failed, the lane
    // pauses, the token is spent, nothing is sent again by itself.
    REQUIRE(s.outcome(id, json{ { "attempt", rd.body["attempt"] }, { "result", "failed" }, { "error", "Not sent by itself: slot 0-0 holds another colour now." } },
                      now + 5)
                .status == 200);
    CHECK(s.snapshot().jobs.at(0).state == State::Failed);
    CHECK(s.snapshot().rules.at(X1C).lane_paused);
    for (Time n = now + 20; n < now + 120; n += 10) {
        const json r2 = x1c_row(n - 2);
        s.observe_printers(json::array({ r2 }), n);
        CHECK(s.auto_tick(json::array({ r2 }), true, n, 12 * 60).ticket.empty());
    }
}

TEST_CASE("work list Bambu store: a row no open window stands behind never gets a ticket", "[WorkList]")
{
    // The hub's row says instance 0 when the window that reported it has gone: nobody to send it.
    TempDir t;
    Store   s(t.store());
    s.load(NOW - 100);
    const std::string file = t.write("Bracket.gcode.3mf", "PK");
    REQUIRE(s.add(add_x1c(0, file), x1c_row(NOW - 102), "desktop", NOW - 100).status == 200);
    REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);
    REQUIRE(s.set_rule(X1C, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, x1c_row(), "desktop", NOW).status == 200);
    REQUIRE(s.plate_clear(X1C, x1c_row(NOW - 1), "desktop", NOW).status == 200);
    json row        = x1c_row(NOW + 8);
    row["instance"] = 0; // no window behind the row
    s.observe_printers(json::array({ row }), NOW + 10);
    CHECK(s.auto_tick(json::array({ row }), true, NOW + 10, 12 * 60).ticket.empty()); // Bambu: not selected by a window
}

// ---- the page --------------------------------------------------------------------------------------------------

TEST_CASE("work list Bambu page: the switch is offered on a LAN X1C and dimmed with its reason elsewhere", "[WorkList]")
{
    for (const bool lan : { true, false }) {
        json row        = x1c_row();
        row["lan_mode"] = lan;
        const Printer p = printer_from_row(row, NOW);
        CHECK(auto_rollout(p) == lan);
        CHECK(manual_only_reason(p).empty() == lan);
        const json out = Slic3r::WorkListPage::page_rows(json::array({ row }), NOW);
        REQUIRE(out.size() == 1);
        CHECK(out[0]["can_auto"] == lan);
        CHECK(out[0]["can_send"] == true);
        CHECK(out[0]["auto_why"].get<std::string>().empty() == lan);
    }
}

// ---- the executor's last check ----------------------------------------------------------------------------------

namespace {

std::string fixture(const char* name) { return (fs::path(TEST_DATA_DIR) / "bambu_reprint" / name).string(); }

BR::Tray tray(int ams, int slot, const std::string& type, const std::string& colour, bool ready = true)
{
    BR::Tray t;
    t.ams_id            = ams;
    t.slot_id           = slot;
    t.tray_id           = ams * 4 + slot;
    t.physical_extruder = 0;
    t.extruder          = -1;
    t.name              = std::string(1, char('A' + ams)) + std::to_string(slot + 1);
    t.type              = type;
    t.display_type      = type;
    t.color             = colour;
    t.exists            = ready;
    t.ready             = ready;
    t.filament_id       = type == "PETG" ? "GFG00" : "GFA00";
    return t;
}

// An idle X1 Carbon in LAN-only mode: white and black PLA in AMS 1, a 0.4 stainless nozzle.
BR::Printer idle_x1c()
{
    BR::Printer pr;
    pr.id                    = X1C;
    pr.name                  = "Workshop X1C";
    pr.model                 = "BL-P001";
    pr.online                = true;
    pr.lan_mode              = true;
    pr.access_code_known     = true;
    pr.lan_route             = true;
    pr.extruder_count        = 1;
    pr.has_ams               = true;
    pr.ams_mapping_supported = true;
    pr.sdcard                = 1;
    pr.diameters             = { { 0.4 } };
    pr.nozzle_hrc            = { 20 };
    pr.trays                 = { tray(0, 0, "PLA", "FFFFFFFF"), tray(0, 1, "PLA", "000000FF") };
    return pr;
}

BR::Env all_on()
{
    BR::Env env;
    env.remembered   = [](const char*) { return true; };
    env.required_hrc = [](const std::string&) { return 0; };
    return env;
}

const char* const X1C_MAPPING = "0:0-0,1:0-1";

BR::Evaluation evaluate_x1c(const BR::Printer& pr, const BR::Job& job, const std::string& mapping = X1C_MAPPING)
{
    BR::Request req;
    req.mapping = mapping;
    return BR::evaluate(pr, job, req, all_on(), job.filament_infos());
}

BR::AutoStartCheck x1c_check()
{
    BR::AutoStartCheck c;
    c.expected_mapping = X1C_MAPPING;
    c.verified         = json::array({ { { "index", 0 }, { "wire", "0-0" }, { "type", "PLA" }, { "colour", "#FFFFFF" } },
                                       { { "index", 1 }, { "wire", "0-1" }, { "type", "PLA" }, { "colour", "#000000" } } });
    return c;
}

} // namespace

TEST_CASE("work list Bambu executor: the last check before an automatic send", "[WorkList][BambuReprint]")
{
    using Slic3r::GUI::BambuReprint::auto_start_refusal;
    const BR::Job job = BR::load_job(fixture("x1c_two_colour.gcode.3mf"));
    REQUIRE(job.error.empty());
    const BR::Printer pr = idle_x1c();
    const BR::Evaluation ev = evaluate_x1c(pr, job);
    REQUIRE(ev.status == 200);
    REQUIRE(ev.can_send);

    CHECK(auto_start_refusal(pr, job, ev, x1c_check()) == "");

    auto refused = [&](const BR::Printer& p, const BR::AutoStartCheck& c, const char* words) {
        const std::string why = auto_start_refusal(p, job, evaluate_x1c(p, job), c);
        INFO(why);
        CHECK_FALSE(why.empty());
        CHECK(why.find(words) != std::string::npos);
    };
    SECTION("the printer")
    {
        BR::Printer p = pr;
        p.lan_mode                   = false;
        refused(p, x1c_check(), ""); // evaluate() or the LAN-only check, in their words
        p             = pr;
        p.nozzle_rack = true;
        refused(p, x1c_check(), "");
        p                = pr;
        p.extruder_count = 2;
        refused(p, x1c_check(), "");
        p          = pr;
        p.printing = true;
        refused(p, x1c_check(), "");
        // The same refusals on an evaluation that passed, in auto_start_refusal()'s own words.
        p          = pr;
        p.lan_mode = false;
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("LAN-only") != std::string::npos);
        p             = pr;
        p.nozzle_rack = true;
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("rack") != std::string::npos);
        p                = pr;
        p.extruder_count = 2;
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("two-nozzle") != std::string::npos);
    }
    SECTION("the nozzle: evaluate() passes what the printer did not report; an automatic start does not")
    {
        BR::Printer p = pr;
        p.diameters                  = { {} };
        CHECK(evaluate_x1c(p, job).status == 200);
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("nozzle diameter") != std::string::npos);
        p            = pr;
        p.nozzle_hrc = { 0 };
        CHECK(evaluate_x1c(p, job).status == 200);
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("nozzle type") != std::string::npos);
        p           = pr;
        p.diameters = { { 0.6 } };
        CHECK_FALSE(auto_start_refusal(p, job, evaluate_x1c(p, job), x1c_check()).empty());
    }
    SECTION("the AMS")
    {
        BR::Printer p = pr;
        p.has_ams                    = false;
        refused(p, x1c_check(), "");
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("AMS") != std::string::npos);
        p                       = pr;
        p.ams_mapping_supported = false;
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("AMS") != std::string::npos);
        p = pr;
        p.blocked_ams_ids.insert("0");
        refused(p, x1c_check(), "");
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("cannot be mapped") != std::string::npos);
    }
    SECTION("the mapping sent must be the one checked")
    {
        BR::AutoStartCheck c = x1c_check();
        c.expected_mapping                 = "0:0-0";
        refused(pr, c, "has no checked AMS slot");
        c                  = x1c_check();
        c.expected_mapping = "";
        refused(pr, c, "missing");
        // evaluate() ran with another mapping than the hub's (swapped slots, both PLA): refused.
        const BR::Evaluation swapped = evaluate_x1c(pr, job, "0:0-1,1:0-0");
        const std::string    why     = auto_start_refusal(pr, job, swapped, x1c_check());
        CHECK_FALSE(why.empty());
        if (swapped.status == 200 && swapped.can_send) CHECK(why.find("not the one that was checked") != std::string::npos);
        c          = x1c_check();
        c.verified = json::array({ c.verified[0] });
        refused(pr, c, "checked slots are missing");
        c                       = x1c_check();
        c.verified[1]["wire"]   = "0-0";
        refused(pr, c, "do not match");
    }
    SECTION("each slot against the live AMS")
    {
        // The hub saw another colour in slot 0-1 than the AMS holds now (a spool swapped since).
        BR::AutoStartCheck seen = x1c_check();
        seen.verified[1]["colour"] = "#111111";
        CHECK(auto_start_refusal(pr, job, ev, seen).find("another colour") != std::string::npos);
        seen.colour_ignore = true; // the job said colour does not matter
        CHECK(auto_start_refusal(pr, job, ev, seen) == "");
        BR::Printer p     = pr;
        p.trays[1].colors = { "000000FF", "FFFFFFFF" };
        CHECK(auto_start_refusal(p, job, ev, x1c_check()).find("multi-colour") != std::string::npos);
        p                          = pr;
        p.trays[1].ready           = false;
        CHECK_FALSE(auto_start_refusal(p, job, evaluate_x1c(p, job), x1c_check()).empty());
        p = pr;
        p.trays[1].type = p.trays[1].display_type = "PETG";
        CHECK_FALSE(auto_start_refusal(p, job, evaluate_x1c(p, job), x1c_check()).empty()); // evaluate() itself flags the type
        // The hub saw PETG there, the slot holds PLA now: refused on the type the hub saw.
        BR::AutoStartCheck c = x1c_check();
        c.verified[1]["type"]              = "PETG";
        refused(pr, c, "no longer holds PETG");
    }
    SECTION("two-nozzle and rack jobs never pass")
    {
        const BR::Job h2d = BR::load_job(fixture("h2d_two_sided.gcode.3mf"));
        REQUIRE(h2d.error.empty());
        BR::Printer p = pr;
        p.extruder_count = 2;
        BR::Evaluation passed;
        passed.status = 200;
        CHECK(auto_start_refusal(p, h2d, passed, x1c_check()).find("two-nozzle") != std::string::npos);
        const BR::Job h2c = BR::load_job(fixture("h2c_rack.gcode.3mf"));
        REQUIRE(h2c.error.empty());
        CHECK_FALSE(auto_start_refusal(p, h2c, passed, x1c_check()).empty());
    }
    SECTION("a refusal of evaluate() is passed on in its own words")
    {
        BR::Evaluation e = ev;
        e.status                        = 409;
        e.error                         = "Workshop X1C is busy printing";
        CHECK(auto_start_refusal(pr, job, e, x1c_check()) == "Workshop X1C is busy printing");
    }
}

// From the sheet to the send, through each hand-over: page message, hub store, ticket, executor.
TEST_CASE("work list Bambu: a manual Start carries exactly the warning the sheet showed", "[WorkList][BambuReprint]")
{
    const BR::Job job = BR::load_job(fixture("x1c_two_colour.gcode.3mf"));
    REQUIRE(job.error.empty());
    BR::Printer pr = idle_x1c();
    pr.diameters   = { { 0.6 } };
    BR::Request req;
    req.mapping  = X1C_MAPPING;
    req.worklist = true;
    auto live    = [&]() { return BR::evaluate(pr, job, req, all_on(), job.filament_infos()); };
    req.preview  = true;
    const json shown = live().preview["confirm_warnings"];
    req.preview      = false;
    REQUIRE(shown.size() == 1);

    TempDir t;
    Store   s(t.store());
    s.load(NOW - 100);
    json row = x1c_row();
    row.erase("nozzle_diameters"); // the hub cannot check the nozzle: a person's Start is allowed (D9)
    const Reply a = s.add(add_x1c(0, t.write("Bracket.gcode.3mf", "PK"), "manual"), row, "desktop", NOW - 100);
    REQUIRE(a.status == 200);
    const std::string id = a.body.value("id", std::string());
    Time              now = NOW;
    std::string       attempt;
    // The overrides the executor gets for a Start with that body.
    auto redeemed = [&](json body) {
        row["status_at"] = now - 1;
        body["rev"]      = rev_of(s);
        const Reply st   = s.start(id, body, row, true, now);
        REQUIRE(st.status == 200);
        attempt        = st.body["attempt"];
        const Reply rd = s.redeem(json{ { "ticket", st.body["ticket"] } }, now);
        REQUIRE(rd.status == 200);
        CHECK(rd.body["trigger"] == "manual");
        return rd.body["overrides"];
    };
    auto back_to_waiting = [&](const std::string& why) {
        REQUIRE(s.outcome(id, json{ { "attempt", attempt }, { "result", "returned" }, { "error", why } }, now).status == 200);
        CHECK(s.snapshot().jobs.at(0).state == State::Queued);
        now += 5;
    };
    const Slic3r::WorkListPage::Message m = Slic3r::WorkListPage::parse_message(
        "worklist_start:" + json{ { "id", id }, { "rev", 1 }, { "plate_clear", true }, { "accept_warnings", { shown[0]["id"] } } }.dump());
    REQUIRE(m.kind == Slic3r::WorkListPage::Message::Kind::Start);

    req.accepted_warnings = Slic3r::WorkListDispatch::accepted_warnings(redeemed(m.body));
    CHECK(live().status == 200);
    // The printer's nozzle changed between the sheet and the send: refused again, the job waits with the reason.
    pr.diameters             = { { 0.8 } };
    const BR::Evaluation ev = live();
    CHECK(ev.status == 409);
    CHECK(ev.needs_person);
    back_to_waiting(ev.error);
    CHECK(s.snapshot().jobs.at(0).attempt.error.find("0.8 mm") != std::string::npos);
    pr.diameters = { { 0.6 } };

    // The same words from a phone accept nothing, even if they got as far as the store.
    json phone  = m.body;
    phone["by"] = "phone";
    req.accepted_warnings = Slic3r::WorkListDispatch::accepted_warnings(redeemed(phone));
    CHECK(req.accepted_warnings.empty());
    CHECK(live().needs_person);
    back_to_waiting("x; send with force=1 to ignore");
    CHECK(s.snapshot().jobs.at(0).attempt.error == "x");

    // An automatic start: refused as ever, in words without force=1, even if something had put an id there.
    CHECK(BR::auto_start_refusal(pr, job, live(), x1c_check()).find("force") == std::string::npos);
    CHECK_FALSE(BR::auto_start_refusal(pr, job, live(), x1c_check()).empty());
    req.accepted_warnings = { shown[0]["id"].get<std::string>() };
    REQUIRE(live().status == 200);
    CHECK(BR::auto_start_refusal(pr, job, live(), x1c_check()).find("nozzle") != std::string::npos);
}
