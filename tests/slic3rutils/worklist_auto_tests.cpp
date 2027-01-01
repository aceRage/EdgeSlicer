#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkListAuto.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <functional>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// Work List PR 7 (tests/design_work_list_queue.md, sections 4.2, 4.5, 9): automatic starts for the
// Snapmaker U1 and Moonraker printers - the rollout gate, the scheduler, the executor's last check,
// the store's tick (crash and double-start safety), lane pauses, quiet hours, notifications and the
// page messages. Time is passed in; nothing sleeps; no printer, no network, no data dir.

namespace {

constexpr Time NOW = 1800000000;

json toolhead(const std::string& type, const std::string& colour, bool loaded = true, double nozzle = 0.4)
{
    return json{ { "type", type }, { "color", colour }, { "loaded", loaded }, { "nozzle", nozzle } };
}

// A U1 row as RemoteAccess::api_printers writes it: watched, fresh, four toolheads.
json u1_row(const std::string& id = "sm:U1-0001", const std::string& status = "standby", Time at = NOW - 2)
{
    return json{ { "id", id },
                 { "name", "U1 " + id.substr(id.size() - 4) },
                 { "kind", "snapmaker" },
                 { "model_key", "Snapmaker U1" },
                 { "model", "Snapmaker U1" },
                 { "online", true },
                 { "watched", true },
                 { "status", status },
                 { "status_at", at },
                 { "task", "last.gcode" },
                 { "stale", false },
                 { "toolheads",
                   { toolhead("PLA", "#FF0000"), toolhead("PETG", "#00FF00"), toolhead("PLA", "#0000FF"), toolhead("TPU", "#FFFFFF") } } };
}

Job auto_job(const std::string& id, const std::string& printer = "sm:U1-0001", const std::string& colour = "#FF0000")
{
    Job j;
    j.id             = id;
    j.title          = "Part " + id;
    j.created        = NOW - 600;
    j.model          = "Snapmaker U1";
    j.nozzles        = { 0.4 };
    j.filaments      = { Filament{ 0, "PLA", colour, 5 } };
    j.target_printer = printer;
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

// The document of a hub with one U1 whose switch is on and whose plate was confirmed.
Document armed(const std::vector<Job>& jobs, const json& row = u1_row())
{
    Document d;
    d.paused = false;
    d.jobs   = jobs;
    Rule r;
    r.auto_start = true;
    const std::string id = row["id"];
    d.rules[id]  = r;
    d.tokens[id] = make_token(printer_from_row(row, NOW - 50), "desktop", NOW - 50);
    return d;
}

std::vector<PrinterView> views(const std::vector<json>& rows, Time state_since = NOW - 3600)
{
    std::vector<PrinterView> out;
    for (const json& r : rows) out.push_back(printer_view(r, NOW, state_since));
    return out;
}

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-auto-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string store() const { return (path / "worklist").string(); }
    std::string write(const std::string& name, const std::string& data) const
    {
        const fs::path p = path / name;
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << data;
        return p.string();
    }
};

long long rev_of(const Store& s) { return s.snapshot().rev; }

json add_auto(long long rev, const std::string& file, const std::string& colour = "#FF0000")
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job",
                   { { "title", "Bracket" },
                     { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4 } } } },
                     { "filaments", { { { "index", 0 }, { "type", "PLA" }, { "colour", colour }, { "grams", 4.0 } } } },
                     { "target", { { "printer", "sm:U1-0001" } } },
                     { "start", "auto" } } } };
}

// A store with one automatic job for the U1, its switch on, the list running; nothing confirmed.
struct Hub
{
    TempDir     t;
    Store       s { t.store() };
    std::string id;
    explicit Hub(const std::string& colour = "#FF0000")
    {
        s.load(NOW - 100);
        const std::string file = t.write("Bracket.gcode", "G28\n");
        id                     = s.add(add_auto(0, file, colour), u1_row(), "desktop", NOW - 100).body.value("id", std::string());
        REQUIRE_FALSE(id.empty());
        REQUIRE(s.set_rule("sm:U1-0001", json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, u1_row(), "desktop",
                           NOW - 100).status == 200);
        REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);
        // The printer has been idle for an hour, as the poll saw it.
        s.observe_printers(json::array({ u1_row("sm:U1-0001", "standby", NOW - 3600) }), NOW - 3600);
    }
    void plate(Time at = NOW - 20) { REQUIRE(s.plate_clear("sm:U1-0001", u1_row("sm:U1-0001", "standby", at - 1), "desktop", at).status == 200); }
    Store::AutoTick tick(Time now = NOW, const json& row = json(), int minute = 12 * 60, bool exec = true)
    {
        const json r = row.is_null() ? u1_row("sm:U1-0001", "standby", now - 2) : row;
        s.observe_printers(json::array({ r }), now);
        return s.auto_tick(json::array({ r }), exec, now, minute);
    }
    const Job& job() const { return snap_.jobs.at(0); }
    Document   snap() { return snap_ = s.snapshot(); }
    Document   snap_;
};

} // namespace

// ---- the rollout and the decision ------------------------------------------------------------------------

TEST_CASE("work list auto: only U1 and Moonraker printers start by themselves in PR 7", "[WorkList]")
{
    Printer p = printer_from_row(u1_row(), NOW);
    CHECK(auto_rollout(p));
    p.kind = "printhost";
    p.id   = "ph:x";
    for (const char* t : { "moonraker", "klipper" }) {
        p.host_type = t;
        CHECK(auto_rollout(p));
    }
    // Elegoo CC1 and Bambu LAN have the ceiling (capability) but wait for their own PRs (D12). PR 8
    // found the CC1 cannot be fully checked and kept it manual (worklist_cc1_tests.cpp).
    p.host_type = "elegoolink";
    CHECK(capability(p).can_auto);
    CHECK_FALSE(auto_rollout(p));
    for (const char* t : { "octoprint", "prusalink", "moonraker_mqtt", "" }) {
        p.host_type = t;
        CHECK_FALSE(auto_rollout(p));
    }
    Printer b;
    b.id              = "01P00A123456789";
    b.kind            = "bambu";
    b.bambu_lan_route = true;
    CHECK(capability(b).can_auto);
    CHECK_FALSE(auto_rollout(b)); // PR 8b: a LAN route alone is not enough (worklist_bambu_tests.cpp)

    // decide() says ManualOnly for them, even with every switch on.
    Document     d    = armed({ auto_job("e1", "ph:cc1") });
    Printer      cc1  = printer_from_row(u1_row("ph:cc1"), NOW);
    cc1.kind          = "printhost";
    cc1.host_type     = "elegoolink";
    Rule         rule;
    rule.auto_start         = true;
    const PlateToken token  = make_token(cc1, "desktop", NOW - 10);
    CHECK(decide(d.jobs[0], cc1, rule, &token, Compat{ Check::Ok, Check::Ok, Check::Ok }, running(), Trigger::Auto).reason == Block::ManualOnly);
    CHECK(decide(d.jobs[0], cc1, rule, &token, Compat{ Check::Ok, Check::Ok, Check::Ok }, running(), Trigger::Manual).start);
}

TEST_CASE("work list auto: anything not checked blocks an automatic start, never a person's", "[WorkList]")
{
    Printer p = printer_from_row(u1_row(), NOW);
    Rule    rule;
    rule.auto_start             = true;
    rule.start_without_slot_data = true; // read, but never passes an automatic start in PR 7
    const PlateToken token      = make_token(p, "desktop", NOW - 10);
    Job              j          = auto_job("a");
    const Compat     ok{ Check::Ok, Check::Ok, Check::Ok };
    REQUIRE(decide(j, p, rule, &token, ok, running(), Trigger::Auto).start);

    Compat c = ok;
    c.nozzle = Check::NotChecked; // a U1 with mixed toolheads: it depends on the mapping
    CHECK(decide(j, p, rule, &token, c, running(), Trigger::Auto).reason == Block::NozzleNotChecked);
    CHECK(decide(j, p, rule, &token, c, running(), Trigger::Manual).start);
    c          = ok;
    c.filament = Check::NotChecked; // the printer lists no slots
    CHECK(decide(j, p, rule, &token, c, running(), Trigger::Auto).reason == Block::FilamentNotChecked);
    CHECK(decide(j, p, rule, &token, c, running(), Trigger::Manual).start);
    c        = ok;
    c.colour = Check::NotChecked;
    CHECK(decide(j, p, rule, &token, c, running(), Trigger::Auto).reason == Block::FilamentNotChecked);
    Printer bare = p;
    bare.nozzles.clear(); // a printer that does not say its nozzle
    const PlateToken t2 = make_token(bare, "desktop", NOW - 10);
    CHECK(decide(j, bare, rule, &t2, ok, running(), Trigger::Auto).reason == Block::NozzleNotChecked);
}

TEST_CASE("work list auto: the executor's last check before an automatic send", "[WorkList]")
{
    const Printer  p    = printer_from_row(u1_row("sm:U1-0001", "standby", NOW - 3), NOW);
    const Snapshot snap = snapshot_of(p);
    CHECK(executor_recheck(p, snap, NOW) == Block::None);
    struct Row
    {
        const char*                   what;
        std::function<void(Printer&)> change;
        Block                         expect;
    };
    const std::vector<Row> rows = {
        { "offline", [](Printer& x) { x.online = false; }, Block::PrinterOffline },
        { "not watched", [](Printer& x) { x.watched = false; }, Block::StatusUnknown },
        { "stale", [](Printer& x) { x.status_at = NOW - 31; }, Block::StatusUnknown },
        { "never read", [](Printer& x) { x.status_at = 0; }, Block::StatusUnknown },
        { "printing", [](Printer& x) { x.state = "printing"; }, Block::PrinterBusy },
        { "paused", [](Printer& x) { x.state = "paused"; }, Block::PrinterBusy },
        { "state unknown", [](Printer& x) { x.state = ""; }, Block::StatusUnknown },
        { "error", [](Printer& x) { x.has_error = true; }, Block::NeedsAttention },
        { "printed something else meanwhile", [](Printer& x) { x.job = "other.gcode"; }, Block::PlateNotCleared },
        { "finished meanwhile", [](Printer& x) { x.state = "finished"; }, Block::PlateNotCleared },
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.what)
        {
            Printer x = p;
            r.change(x);
            CHECK(std::string(block_name(executor_recheck(x, snap, NOW))) == block_name(r.expect));
        }
    }
}

// ---- the scheduler -----------------------------------------------------------------------------------------

TEST_CASE("work list auto: one start, with the token, onto the verified toolhead", "[WorkList]")
{
    const Document d    = armed({ auto_job("a"), auto_job("b") });
    const AutoPlan plan = plan_auto(d, views({ u1_row() }), running());
    REQUIRE(plan.has_pick);
    CHECK(plan.pick.job_id == "a");
    CHECK(plan.pick.printer == "sm:U1-0001");
    // The red PLA is T1 (wire 0): the send gets that slot, not "any PLA" (T3 holds blue PLA).
    CHECK(plan.pick.overrides.value("mapping", std::string()) == "0:0");
    CHECK(plan.waits.count("a") == 0);
    REQUIRE(plan.waits.count("b") == 1); // behind a, on the same printer
    // A blue job maps onto T3.
    const AutoPlan blue = plan_auto(armed({ auto_job("c", "sm:U1-0001", "#0000FF") }), views({ u1_row() }), running());
    REQUIRE(blue.has_pick);
    CHECK(blue.pick.overrides.value("mapping", std::string()) == "0:2");
}

TEST_CASE("work list auto: each gate alone keeps the scheduler from starting", "[WorkList]")
{
    struct Row
    {
        const char*                                       what;
        std::function<void(Document&, json&, Context&)> change;
        Block                                             expect;
    };
    const std::vector<Row> rows = {
        { "no plate token", [](Document& d, json&, Context&) { d.tokens.clear(); }, Block::PlateNotCleared },
        { "token used", [](Document& d, json&, Context&) { d.tokens["sm:U1-0001"].used = true; }, Block::PlateNotCleared },
        { "token older than a day", [](Document& d, json&, Context&) { d.tokens["sm:U1-0001"].created = NOW - TOKEN_MAX_AGE_S - 1; },
          Block::PlateNotCleared },
        { "printer switch off", [](Document& d, json&, Context&) { d.rules["sm:U1-0001"].auto_start = false; }, Block::AutoStartOff },
        { "no rule at all", [](Document& d, json&, Context&) { d.rules.clear(); }, Block::AutoStartOff },
        { "job is manual", [](Document& d, json&, Context&) { d.jobs[0].auto_start = false; }, Block::None },
        { "list paused", [](Document& d, json&, Context& c) { d.paused = true; c.paused = true; }, Block::WorkListPaused },
        { "stale row", [](Document&, json& r, Context&) { r["stale"] = true; }, Block::StatusUnknown },
        { "old status", [](Document&, json& r, Context&) { r["status_at"] = NOW - 40; }, Block::StatusUnknown },
        { "not watched", [](Document&, json& r, Context&) { r["watched"] = false; }, Block::StatusUnknown },
        { "offline", [](Document&, json& r, Context&) { r["online"] = false; }, Block::PrinterOffline },
        { "printing", [](Document&, json& r, Context&) { r["status"] = "printing"; }, Block::PrinterBusy },
        { "not before", [](Document& d, json&, Context&) { d.jobs[0].not_before = NOW + 600; }, Block::NotBefore },
        { "quiet hours", [](Document&, json&, Context& c) { c.quiet = QuietHours{ 11 * 60, 13 * 60 }; }, Block::QuietHours },
        { "quiet hours over midnight", [](Document&, json&, Context& c) { c.quiet = QuietHours{ 22 * 60, 7 * 60 }; c.minute_of_day = 23 * 60; },
          Block::QuietHours },
        { "lane paused", [](Document& d, json&, Context&) { d.rules["sm:U1-0001"].lane_paused = true; }, Block::LanePaused },
        { "a send in doubt on the printer",
          [](Document& d, json&, Context&) {
              Job u           = auto_job("u");
              u.state         = State::Unknown;
              u.attempt.id    = "x";
              u.attempt.printer = "sm:U1-0001";
              d.jobs.insert(d.jobs.begin(), u);
          },
          Block::NeedsAttention },
        { "stagger", [](Document&, json&, Context& c) { c.last_start_at = NOW - 10; }, Block::Stagger },
        { "another dispatch", [](Document&, json&, Context& c) { c.dispatch_running = true; }, Block::DispatchBusy },
        { "no slicer window", [](Document&, json&, Context& c) { c.executor_available = false; }, Block::NeedsSlicer },
        { "colour differs", [](Document& d, json&, Context&) { d.jobs[0].filaments[0].colour = "#123456"; }, Block::FilamentMismatch },
        { "no toolhead data", [](Document&, json& r, Context&) { r.erase("toolheads"); }, Block::NozzleNotChecked },
        { "on hold", [](Document& d, json&, Context&) { d.jobs[0].hold = true; }, Block::None },
        { "manual job ahead in the lane",
          [](Document& d, json&, Context&) {
              Job m        = auto_job("m");
              m.auto_start = false;
              d.jobs.insert(d.jobs.begin(), m);
          },
          Block::ManualStart },
        { "ours printing on it",
          [](Document& d, json&, Context&) {
              Job p             = auto_job("p");
              p.state           = State::Printing;
              p.attempt.id      = "y";
              p.attempt.printer = "sm:U1-0001";
              d.jobs.push_back(p);
          },
          Block::PrinterBusy },
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.what)
        {
            Document d   = armed({ auto_job("a") });
            json     row = u1_row();
            Context  ctx = running();
            r.change(d, row, ctx);
            const AutoPlan plan = plan_auto(d, views({ row }), ctx);
            CHECK_FALSE(plan.has_pick);
            const auto w = plan.waits.find("a");
            if (r.expect == Block::None) {
                CHECK(w == plan.waits.end()); // not an automatic job waiting (manual / on hold)
            } else {
                REQUIRE(w != plan.waits.end());
                CHECK(std::string(block_name(w->second.reason)) == block_name(r.expect));
            }
        }
    }
}

TEST_CASE("work list auto: the global order across printers and pools", "[WorkList]")
{
    // Two U1s, both armed. The order says b (U1-0002) comes before a (U1-0001): b starts first,
    // and only one start per tick.
    Document d = armed({ auto_job("b", "sm:U1-0002"), auto_job("a", "sm:U1-0001") });
    Rule     r;
    r.auto_start              = true;
    d.rules["sm:U1-0002"]     = r;
    d.tokens["sm:U1-0002"]    = make_token(printer_from_row(u1_row("sm:U1-0002"), NOW - 50), "desktop", NOW - 50);
    AutoPlan plan             = plan_auto(d, views({ u1_row("sm:U1-0001"), u1_row("sm:U1-0002") }), running());
    REQUIRE(plan.has_pick);
    CHECK(plan.pick.job_id == "b");
    CHECK(plan.waits.at("a").reason == Block::DispatchBusy);

    // A pool job goes to a printer of its model that is ready; a busy one is passed.
    Job pool            = auto_job("pool", "");
    pool.target_model   = "Snapmaker U1";
    Document dp         = armed({ pool });
    dp.rules["sm:U1-0002"]  = r;
    dp.tokens["sm:U1-0002"] = make_token(printer_from_row(u1_row("sm:U1-0002"), NOW - 50), "desktop", NOW - 50);
    plan = plan_auto(dp, views({ u1_row("sm:U1-0001", "printing"), u1_row("sm:U1-0002") }), running());
    REQUIRE(plan.has_pick);
    CHECK(plan.pick.printer == "sm:U1-0002");
    // No printer of the model at all.
    plan = plan_auto(dp, views({}), running());
    CHECK_FALSE(plan.has_pick);
    CHECK(plan.waits.at("pool").reason == Block::NoPrinterOfModel);
    // A printer-targeted job whose printer the hub does not know right now.
    plan = plan_auto(armed({ auto_job("x", "sm:GONE") }), views({ u1_row() }), running());
    CHECK_FALSE(plan.has_pick);
    CHECK(plan.waits.at("x").reason == Block::StatusUnknown);
}

TEST_CASE("work list auto: the verified mapping is all or nothing", "[WorkList]")
{
    const json   row = u1_row();
    const Loaded l   = loaded_from_row(row);
    Job          j   = auto_job("a");
    j.filaments      = { Filament{ 0, "PLA", "#FF0000", 5 }, Filament{ 1, "PETG", "#00FF00", 2 } };
    Report r         = check_job_row(j, row, NOW);
    CHECK(verified_mapping(r, l) == "0:0,1:1");
    j.filaments[1].colour = "#00FF01"; // exact: one shade off is another colour
    r                     = check_job_row(j, row, NOW);
    CHECK(verified_mapping(r, l).empty());
    // Not a toolhead printer: nothing is verified for the send.
    Loaded ams = l;
    ams.kind   = "ams";
    CHECK(verified_mapping(check_job_row(auto_job("b"), row, NOW), ams).empty());
}

// Filament 1 (red) prints on the G-code's tool 2 at 0.6 mm, filament 2 (blue) on tool 1 at 0.4 mm.
TEST_CASE("work list auto: moved filaments start only on toolheads with their nozzle", "[WorkList]")
{
    Job      j = auto_job("a");
    Filament red{ 0, "PLA", "#FF0000", 5, 1 }, blue{ 1, "PLA", "#0000FF", 2, 0 };
    red.nozzle  = 0.6;
    blue.nozzle = 0.4;
    red.flow = blue.flow = "standard";
    j.nozzles            = { 0.4, 0.6, 0.4, 0.4 };
    j.filaments          = { red, blue };
    auto row = [](const json& heads) {
        json r         = u1_row();
        r["toolheads"] = heads;
        return r;
    };
    auto plan = [&](const json& r, const Job& job) { return plan_auto(armed({ job }, r), views({ r }), running()); };

    // The project's filament numbers, each on the toolhead with its colour and its nozzle.
    AutoPlan p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6), toolhead("PETG", "#FFFFFF") }), j);
    REQUIRE(p.has_pick);
    CHECK(p.pick.overrides["mapping"] == "0:1,1:0");
    // Both colours are there twice: only the ones that fit are used.
    p = plan(row({ toolhead("PLA", "#FF0000"), toolhead("PLA", "#0000FF", true, 0.6), toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6) }), j);
    REQUIRE(p.has_pick);
    CHECK(p.pick.overrides["mapping"] == "0:3,1:2");
    // Red only on a 0.4 toolhead: blocked, and said.
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000") }), j);
    CHECK_FALSE(p.has_pick);
    CHECK(p.waits["a"].reason == Block::NozzleMismatch);
    // One toolhead does not report its size, or the job does not say what red was sliced for: not checked.
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6), toolhead("PLA", "#FFFFFF", true, 0) }), j);
    CHECK_FALSE(p.has_pick);
    CHECK(p.waits["a"].reason == Block::NozzleNotChecked);
    Job unsaid                 = j;
    unsaid.filaments[0].nozzle = 0;
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6) }), unsaid);
    CHECK_FALSE(p.has_pick);
    CHECK(p.waits["a"].reason == Block::NozzleNotChecked);
    // A High Flow slice waits while the printer does not say it has a High Flow nozzle.
    Job high               = j;
    high.filaments[0].flow = "high_flow";
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6) }), high);
    CHECK_FALSE(p.has_pick);
    CHECK(p.waits["a"].reason == Block::NozzleNotChecked);
    // A mapping the person fixed: used while it fits, held when a toolhead has another nozzle.
    Job fixed     = j;
    fixed.mapping = json{ { "kind", "slots" }, { "wire", "0:1,1:0" } };
    CHECK(plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6) }), fixed).has_pick);
    // One toolhead chosen (red on T4), the other left automatic: both go out as checked.
    Job part     = j;
    part.mapping = json{ { "kind", "slots" }, { "wire", "0:3" } };
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000", true, 0.6), toolhead("PETG", "#FFFFFF"), toolhead("PLA", "#FF0000", true, 0.6) }), part);
    REQUIRE(p.has_pick);
    CHECK(p.pick.overrides["mapping"] == "0:3,1:0");
    p = plan(row({ toolhead("PLA", "#0000FF"), toolhead("PLA", "#FF0000"), toolhead("PLA", "#FF0000", true, 0.6) }), fixed);
    CHECK_FALSE(p.has_pick);
    CHECK(p.waits["a"].reason == Block::FilamentMismatch);
}

TEST_CASE("work list auto: notifications once per job and reason", "[WorkList]")
{
    CHECK(reason_notifies(Block::PlateNotCleared));
    CHECK(reason_notifies(Block::FilamentMismatch));
    CHECK(reason_notifies(Block::LanePaused));
    CHECK(reason_notifies(Block::NeedsAttention));
    for (Block b : { Block::PrinterBusy, Block::Stagger, Block::Cooldown, Block::NotBefore, Block::QuietHours, Block::WorkListPaused,
                     Block::StatusUnknown, Block::DispatchBusy, Block::AutoStartOff })
        CHECK_FALSE(reason_notifies(b));
    CHECK(should_notify(Block::None, Block::PlateNotCleared));
    CHECK_FALSE(should_notify(Block::PlateNotCleared, Block::PlateNotCleared));
    CHECK(should_notify(Block::PlateNotCleared, Block::FilamentMismatch));
    CHECK_FALSE(should_notify(Block::None, Block::Stagger));
    CHECK(wait_text(Block::PlateNotCleared, "U1 #2").find("U1 #2") != std::string::npos);
}

// ---- the store: rules, the tick, crash and double-start safety ---------------------------------------------

TEST_CASE("work list auto store: the switch is the PC's, off by default, and needs the warning", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    CHECK(s.snapshot().rules.empty());
    CHECK(s.snapshot().paused);
    const json on = { { "rev", 0 }, { "auto_start", true }, { "acknowledged", true } };
    CHECK(s.set_rule("sm:U1-0001", on, u1_row(), "phone", NOW).status == 403);
    json no_ack = on;
    no_ack.erase("acknowledged");
    CHECK(s.set_rule("sm:U1-0001", no_ack, u1_row(), "desktop", NOW).body["code"] == "acknowledge_required");
    CHECK(s.set_rule("sm:U1-0001", on, json(), "desktop", NOW).status == 404);
    json cc1          = u1_row("ph:cc1");
    cc1["kind"]       = "printhost";
    cc1["host_type"]  = "elegoolink";
    CHECK(s.set_rule("ph:cc1", on, cc1, "desktop", NOW).body["code"] == "manual_only");
    json stale_rev = on;
    stale_rev["rev"] = 5;
    CHECK(s.set_rule("sm:U1-0001", stale_rev, u1_row(), "desktop", NOW).status == 409);
    REQUIRE(s.set_rule("sm:U1-0001", on, u1_row(), "desktop", NOW).status == 200);
    CHECK(s.snapshot().rules.at("sm:U1-0001").auto_start);
    // Off is always allowed, for any type, without the warning.
    REQUIRE(s.set_rule("sm:U1-0001", json{ { "rev", rev_of(s) }, { "auto_start", false } }, json(), "desktop", NOW).status == 200);
    CHECK_FALSE(s.snapshot().rules.at("sm:U1-0001").auto_start);
    // Settings and lane resume: PC only, validated.
    CHECK(s.set_settings(json{ { "rev", rev_of(s) }, { "quiet_hours", { { "start_min", 1320 }, { "end_min", 420 } } } }, "phone").status == 403);
    CHECK(s.set_settings(json{ { "rev", rev_of(s) }, { "quiet_hours", { { "start_min", 1320 }, { "end_min", 1320 } } } }, "desktop").status == 400);
    CHECK(s.set_settings(json{ { "rev", rev_of(s) }, { "stagger_s", 5 } }, "desktop").status == 400);
    REQUIRE(s.set_settings(json{ { "rev", rev_of(s) }, { "quiet_hours", { { "start_min", 1320 }, { "end_min", 420 } } } }, "desktop").status == 200);
    CHECK(s.snapshot().settings.quiet.start_min == 1320);
    CHECK(s.list(NOW).body["settings"]["quiet_hours"]["end_min"] == 420);
    REQUIRE(s.set_settings(json{ { "rev", rev_of(s) }, { "quiet_hours", nullptr } }, "desktop").status == 200);
    CHECK(s.snapshot().settings.quiet.start_min < 0);
    CHECK(s.resume_lane("sm:U1-0001", json{ { "rev", rev_of(s) } }, "phone").status == 403);
    // Routes.
    CHECK(parse_route("POST", "/printers/sm%3AU1-0001/rule").kind == Route::Kind::Rule);
    CHECK(parse_route("POST", "/printers/sm%3AU1-0001/rule").id == "sm%3AU1-0001");
    CHECK(parse_route("POST", "/printers/sm%3AU1-0001/resume").kind == Route::Kind::Resume);
    CHECK(parse_route("POST", "/settings").kind == Route::Kind::Settings);
    CHECK(parse_route("GET", "/settings").kind == Route::Kind::None);
    CHECK(parse_route("POST", "/printers/x/start").kind == Route::Kind::None);
    CHECK(parse_route("POST", "/printers//rule").kind == Route::Kind::None);
}

TEST_CASE("work list auto store: one start per plate confirmation, written down first", "[WorkList]")
{
    Hub h;
    // Nothing confirmed: nothing starts, the owner is told once.
    CHECK(h.tick(NOW).ticket.empty());
    CHECK(h.tick(NOW + 10).ticket.empty());
    std::vector<json> n = h.s.take_notices();
    REQUIRE(n.size() == 1);
    CHECK(n[0]["code"] == "worklist_plate_not_cleared");
    CHECK(h.s.list(NOW + 10).body["jobs"][0]["auto_wait"]["reason"] == "plate_not_cleared");
    CHECK(h.s.wants_watching(NOW + 10)); // armed: the rows must be kept fresh

    h.plate(NOW + 15);
    const Store::AutoTick t = h.tick(NOW + 20);
    REQUIRE_FALSE(t.ticket.empty());
    CHECK(t.job_id == h.id);
    Document d = h.snap();
    CHECK(h.job().state == State::Sending); // persisted before the ticket left
    CHECK(h.job().attempt.trigger == "auto");
    CHECK(h.job().attempt.token_created == NOW + 15);
    CHECK(d.tokens.at("sm:U1-0001").used);
    CHECK(d.last_start_at == NOW + 20);
    // A reload sees the same (it was saved): and a crash now would make it Unknown, never resent.
    {
        Store again(h.t.store());
        again.load(NOW + 21);
        CHECK(again.snapshot().jobs[0].state == State::Unknown);
        CHECK(again.snapshot().rules.at("sm:U1-0001").lane_paused);
    }
    // No second start while this one is in flight.
    CHECK(h.tick(NOW + 25).ticket.empty());
    // The executor redeems: the ticket says automatic and carries the token's snapshot for its check.
    const Reply rd = h.s.redeem(json{ { "ticket", t.ticket } }, NOW + 26);
    REQUIRE(rd.status == 200);
    CHECK(rd.body["trigger"] == "auto");
    CHECK(rd.body["token_snapshot"]["job"] == "last.gcode");
    CHECK(rd.body["overrides"]["mapping"] == "0:0");
    CHECK(h.s.redeem(json{ { "ticket", t.ticket } }, NOW + 26).status == 410); // single use
    REQUIRE(h.s.outcome(h.id, json{ { "attempt", h.snap().jobs[0].attempt.id }, { "result", "sent" } }, NOW + 30).status == 200);
    n = h.s.take_notices();
    REQUIRE(n.size() == 1);
    CHECK(n[0]["kind"] == "started");
}

TEST_CASE("work list auto store: a finished print waits for a new token and the cooldown", "[WorkList]")
{
    Hub h;
    h.plate(NOW - 10);
    const Store::AutoTick t = h.tick(NOW);
    REQUIRE_FALSE(t.ticket.empty());
    REQUIRE(h.s.redeem(json{ { "ticket", t.ticket } }, NOW).status == 200);
    REQUIRE(h.s.outcome(h.id, json{ { "attempt", h.snap().jobs[0].attempt.id }, { "result", "sent" }, { "file", "Bracket.gcode" } }, NOW + 1).status ==
            200);
    // A second automatic job, queued behind.
    const std::string file = h.t.write("Second.gcode", "G28\n");
    const std::string id2  = h.s.add(add_auto(rev_of(h.s), file), u1_row(), "desktop", NOW + 2).body.value("id", std::string());
    REQUIRE_FALSE(id2.empty());
    json printing = u1_row("sm:U1-0001", "printing", NOW + 40);
    printing["task"] = "Bracket.gcode";
    CHECK(h.tick(NOW + 40, printing).ticket.empty());
    json done        = u1_row("sm:U1-0001", "complete", NOW + 100);
    done["task"]     = "Bracket.gcode";
    CHECK(h.tick(NOW + 100, done).ticket.empty()); // finished: the job is Done; the token was spent
    REQUIRE(h.snap().jobs.size() == 1);
    CHECK(h.snap().tokens.at("sm:U1-0001").used);
    // Just finished: the cooldown comes first (the plate may still be hot or held by the part).
    CHECK(h.s.list(NOW + 100).body["jobs"][0]["auto_wait"]["reason"] == "cooldown");
    json done2         = done;
    done2["status_at"] = NOW + 164;
    CHECK(h.tick(NOW + 165, done2).ticket.empty());
    CHECK(h.s.list(NOW + 165).body["jobs"][0]["auto_wait"]["reason"] == "plate_not_cleared");
    REQUIRE(h.s.plate_clear("sm:U1-0001", done2, "phone", NOW + 166).status == 200);
    json done3         = done;
    done3["status_at"] = NOW + 169;
    const Store::AutoTick t2 = h.tick(NOW + 170, done3);
    CHECK_FALSE(t2.ticket.empty());
    CHECK(t2.job_id == id2);
}

TEST_CASE("work list auto store: a failed or doubtful automatic send pauses the lane and is not retried", "[WorkList]")
{
    for (const char* result : { "failed", "lost" }) {
        DYNAMIC_SECTION(result)
        {
            Hub h;
            h.plate(NOW - 10);
            const Store::AutoTick t = h.tick(NOW);
            REQUIRE_FALSE(t.ticket.empty());
            REQUIRE(h.s.redeem(json{ { "ticket", t.ticket } }, NOW).status == 200);
            REQUIRE(h.s.outcome(h.id, json{ { "attempt", h.snap().jobs[0].attempt.id }, { "result", result }, { "error", "HTTP 500" } }, NOW + 5)
                        .status == 200);
            CHECK(h.snap().jobs[0].state == (std::string(result) == "failed" ? State::Failed : State::Unknown));
            CHECK(h.snap().rules.at("sm:U1-0001").lane_paused);
            CHECK(h.s.take_notices().size() == 1);
            // Queue it again with a fresh plate confirmation: the lane still waits for a person.
            if (std::string(result) == "failed") REQUIRE(h.s.requeue(h.id, json{ { "rev", rev_of(h.s) } }).status == 200);
            h.plate(NOW + 100);
            CHECK(h.tick(NOW + 200).ticket.empty());
            REQUIRE(h.s.resume_lane("sm:U1-0001", json{ { "rev", rev_of(h.s) } }, "desktop").status == 200);
            const Store::AutoTick again = h.tick(NOW + 210);
            if (std::string(result) == "failed") {
                CHECK_FALSE(again.ticket.empty()); // queued again by a person, lane resumed, plate confirmed
            } else {
                CHECK(again.ticket.empty()); // the send in doubt still blocks the printer
                CHECK(h.s.list(NOW + 210).body["jobs"][0].value("auto_wait", json::object()).empty()); // Unknown is not waiting
                REQUIRE(h.s.printed(h.id, json{ { "rev", rev_of(h.s) } }, NOW + 220).status == 200);
                CHECK(h.snap().jobs.empty());
            }
        }
    }
}

TEST_CASE("work list auto store: a hub restart mid-send leaves Unknown, a paused lane, no start", "[WorkList]")
{
    TempDir     t;
    std::string id;
    {
        Store s(t.store());
        s.load(NOW - 100);
        id = s.add(add_auto(0, t.write("Bracket.gcode", "G28\n")), u1_row(), "desktop", NOW - 100).body.value("id", std::string());
        REQUIRE(s.set_rule("sm:U1-0001", json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, u1_row(), "desktop", NOW).status ==
                200);
        REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);
        s.observe_printers(json::array({ u1_row("sm:U1-0001", "standby", NOW - 3600) }), NOW - 3600);
        REQUIRE(s.plate_clear("sm:U1-0001", u1_row("sm:U1-0001", "standby", NOW - 6), "desktop", NOW - 5).status == 200);
        REQUIRE_FALSE(s.auto_tick(json::array({ u1_row() }), true, NOW, 720).ticket.empty());
        // The hub dies here: the ticket was never redeemed, nothing answered.
    }
    Store s(t.store());
    s.load(NOW + 30);
    REQUIRE(s.snapshot().jobs.size() == 1);
    CHECK(s.snapshot().jobs[0].state == State::Unknown);
    CHECK(s.snapshot().rules.at("sm:U1-0001").lane_paused);
    CHECK_FALSE(s.notice().empty());
    // A second job and a fresh plate confirmation: still nothing, and the stagger stamp survived.
    REQUIRE(s.add(add_auto(rev_of(s), t.write("Two.gcode", "G28\n")), u1_row(), "desktop", NOW + 31).status == 200);
    CHECK(s.snapshot().last_start_at == NOW);
    REQUIRE(s.plate_clear("sm:U1-0001", u1_row("sm:U1-0001", "standby", NOW + 99), "desktop", NOW + 100).status == 200);
    s.observe_printers(json::array({ u1_row("sm:U1-0001", "standby", NOW + 99) }), NOW + 100);
    CHECK(s.auto_tick(json::array({ u1_row("sm:U1-0001", "standby", NOW + 199) }), true, NOW + 200, 720).ticket.empty());
    // Resuming the lane is not enough while the job in doubt is unresolved.
    REQUIRE(s.resume_lane("sm:U1-0001", json{ { "rev", rev_of(s) } }, "desktop").status == 200);
    CHECK(s.auto_tick(json::array({ u1_row("sm:U1-0001", "standby", NOW + 209) }), true, NOW + 210, 720).ticket.empty());
    CHECK(s.list(NOW + 210).body["jobs"][1]["auto_wait"]["reason"] == "needs_attention");
}

TEST_CASE("work list auto store: an undelivered or unanswered automatic ticket", "[WorkList]")
{
    {
        // Delivered to nobody before it was redeemed: Failed (nothing left the PC), lane paused.
        Hub h;
        h.plate(NOW - 10);
        const Store::AutoTick t = h.tick(NOW);
        REQUIRE_FALSE(t.ticket.empty());
        h.s.dispatch_undelivered(t.ticket, "no window", NOW + 1);
        CHECK(h.snap().jobs[0].state == State::Failed);
        CHECK(h.snap().rules.at("sm:U1-0001").lane_paused);
    }
    {
        // Redeemed, then the hub lost the window's answer: the send may have begun -> Unknown.
        Hub h;
        h.plate(NOW - 10);
        const Store::AutoTick t = h.tick(NOW);
        REQUIRE(h.s.redeem(json{ { "ticket", t.ticket } }, NOW).status == 200);
        h.s.dispatch_undelivered(t.ticket, "timed out", NOW + 1);
        CHECK(h.snap().jobs[0].state == State::Unknown);
    }
    {
        // Never redeemed: the poll fails it after the ticket's life.
        Hub h;
        h.plate(NOW - 10);
        REQUIRE_FALSE(h.tick(NOW).ticket.empty());
        h.tick(NOW + Store::TICKET_TTL_S + 5);
        CHECK(h.snap().jobs[0].state == State::Failed);
        CHECK(h.snap().rules.at("sm:U1-0001").lane_paused);
    }
}

TEST_CASE("work list auto store: a failed or cancelled print pauses the lane (D14)", "[WorkList]")
{
    Hub h;
    h.plate(NOW - 10);
    const Store::AutoTick t = h.tick(NOW);
    REQUIRE(h.s.redeem(json{ { "ticket", t.ticket } }, NOW).status == 200);
    REQUIRE(h.s.outcome(h.id, json{ { "attempt", h.snap().jobs[0].attempt.id }, { "result", "sent" }, { "file", "Bracket.gcode" } }, NOW + 1).status == 200);
    json printing    = u1_row("sm:U1-0001", "printing", NOW + 20);
    printing["task"] = "Bracket.gcode";
    h.tick(NOW + 20, printing);
    json cancelled    = u1_row("sm:U1-0001", "cancelled", NOW + 60);
    cancelled["task"] = "Bracket.gcode";
    h.tick(NOW + 60, cancelled);
    CHECK(h.snap().jobs[0].state == State::Cancelled);
    CHECK(h.snap().rules.at("sm:U1-0001").lane_paused);
    CHECK(h.s.list(NOW + 60).body["rules"]["sm:U1-0001"]["lane_paused"] == true);
}

TEST_CASE("work list auto store: not before, quiet hours, a paused list and no window", "[WorkList]")
{
    Hub h;
    h.plate(NOW - 10);
    // Quiet hours from 11:00 to 13:00; it is 12:00.
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "quiet_hours", { { "start_min", 660 }, { "end_min", 780 } } } }, "desktop").status == 200);
    CHECK(h.tick(NOW, json(), 12 * 60).ticket.empty());
    CHECK(h.s.list(NOW).body["jobs"][0]["auto_wait"]["reason"] == "quiet_hours");
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "quiet_hours", nullptr } }, "desktop").status == 200);
    // Not before an hour from now.
    REQUIRE(h.s.edit(h.id, json{ { "rev", rev_of(h.s) }, { "not_before", NOW + 3600 } }, u1_row(), NOW).status == 200);
    CHECK(h.tick(NOW + 1).ticket.empty());
    CHECK(h.s.list(NOW + 1).body["jobs"][0]["auto_wait"]["reason"] == "not_before");
    // The list paused.
    REQUIRE(h.s.set_paused(json{ { "paused", true } }).status == 200);
    CHECK(h.tick(NOW + 3601).ticket.empty());
    CHECK(h.s.list(NOW + 3601).body["jobs"][0]["auto_wait"]["reason"] == "worklist_paused");
    REQUIRE(h.s.set_paused(json{ { "paused", false } }).status == 200);
    // An hour unwatched voided the plate confirmation (D7 watch gap): a person confirms again.
    CHECK(h.snap().tokens.at("sm:U1-0001").voided);
    h.plate(NOW + 3602);
    // No slicer window (or EDGE_WORKLIST_NO_DISPATCH=1): the hub says no executor.
    CHECK(h.tick(NOW + 3603, json(), 720, false).ticket.empty());
    CHECK(h.s.list(NOW + 3603).body["jobs"][0]["auto_wait"]["reason"] == "needs_slicer");
    // All clear: it starts.
    CHECK_FALSE(h.tick(NOW + 3604).ticket.empty());
}

TEST_CASE("work list auto store: a print seen from elsewhere voids the token (two hubs)", "[WorkList]")
{
    Hub h;
    h.plate(NOW - 10);
    // Another PC started a print on it between two polls: the token is void, nothing starts after.
    json other    = u1_row("sm:U1-0001", "printing", NOW);
    other["task"] = "from_another_pc.gcode";
    CHECK(h.tick(NOW, other).ticket.empty());
    CHECK(h.snap().tokens.at("sm:U1-0001").voided);
    json idle     = u1_row("sm:U1-0001", "complete", NOW + 200);
    idle["task"]  = "from_another_pc.gcode";
    CHECK(h.tick(NOW + 200, idle).ticket.empty());
    CHECK(h.s.list(NOW + 200).body["jobs"][0]["auto_wait"]["reason"] == "cooldown");
    idle["status_at"] = NOW + 299;
    CHECK(h.tick(NOW + 300, idle).ticket.empty());
    CHECK(h.s.list(NOW + 300).body["jobs"][0]["auto_wait"]["reason"] == "plate_not_cleared");
    CHECK(h.snap().tokens.at("sm:U1-0001").voided);
}

TEST_CASE("work list auto store: the hub watches the printers only while something is armed", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    CHECK_FALSE(s.wants_watching(NOW));
    REQUIRE(s.add(add_auto(0, t.write("B.gcode", "G28\n")), u1_row(), "desktop", NOW).status == 200);
    CHECK_FALSE(s.wants_watching(NOW)); // paused, switch off
    REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);
    CHECK_FALSE(s.wants_watching(NOW)); // switch off
    REQUIRE(s.set_rule("sm:U1-0001", json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, u1_row(), "desktop", NOW).status == 200);
    CHECK(s.wants_watching(NOW));
}

// ---- the page --------------------------------------------------------------------------------------------

TEST_CASE("work list auto page: the switch, a lane resume and quiet hours", "[WorkList]")
{
    using WorkListPage::Message;
    using WorkListPage::parse_message;
    Message m = parse_message("worklist_rule:{\"printer\":\"sm:U1-0001\",\"rev\":4,\"auto_start\":true,\"acknowledged\":true}");
    REQUIRE(m.kind == Message::Kind::Rule);
    CHECK(m.id == "sm:U1-0001");
    CHECK(m.body == json({ { "rev", 4 }, { "auto_start", true }, { "acknowledged", true } }));
    m = parse_message("worklist_rule:{\"printer\":\"sm:U1-0001\",\"rev\":4,\"auto_start\":false,\"start_without_slot_data\":true}");
    REQUIRE(m.kind == Message::Kind::Rule);
    CHECK(m.body == json({ { "rev", 4 }, { "auto_start", false } })); // nothing else reaches the hub
    for (const char* bad : { "worklist_rule:{\"printer\":\"host\",\"rev\":1,\"auto_start\":true}",
                             "worklist_rule:{\"printer\":\"sm:U1\",\"auto_start\":true}",
                             "worklist_rule:{\"printer\":\"sm:U1\",\"rev\":1,\"auto_start\":\"yes\"}",
                             "worklist_rule:{\"printer\":\"sm:U1\",\"rev\":1,\"auto_start\":true,\"acknowledged\":1}",
                             "worklist_resume:x:sm:U1", "worklist_resume:3:connect", "worklist_settings:{\"rev\":1}",
                             "worklist_settings:{\"rev\":1,\"quiet_hours\":{\"start_min\":1440,\"end_min\":2}}",
                             "worklist_settings:{\"rev\":1,\"quiet_hours\":{\"start_min\":60,\"end_min\":60}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"start\":\"always\"}" })
        CHECK(parse_message(bad).kind == Message::Kind::Invalid);
    m = parse_message("worklist_resume:7:sm:U1-0001");
    REQUIRE(m.kind == Message::Kind::Resume);
    CHECK(m.id == "sm:U1-0001");
    CHECK(m.body == json({ { "rev", 7 } }));
    m = parse_message("worklist_settings:{\"rev\":2,\"quiet_hours\":{\"start_min\":1320,\"end_min\":420}}");
    REQUIRE(m.kind == Message::Kind::Settings);
    CHECK(m.body["quiet_hours"]["start_min"] == 1320);
    m = parse_message("worklist_settings:{\"rev\":2,\"quiet_hours\":null}");
    REQUIRE(m.kind == Message::Kind::Settings);
    CHECK(m.body["quiet_hours"].is_null());
    // PR 7: the start rule and not-before reach the hub from the edit dialog.
    m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":1,\"start\":\"auto\",\"not_before\":1800000000}");
    REQUIRE(m.kind == Message::Kind::Edit);
    CHECK(m.body == json({ { "rev", 1 }, { "start", "auto" }, { "not_before", 1800000000 } }));
    // The rows say which printers the switch is offered for.
    json cc1         = u1_row("ph:cc1");
    cc1["kind"]      = "printhost";
    cc1["host_type"] = "elegoolink";
    const json rows  = WorkListPage::page_rows(json::array({ u1_row(), cc1 }), NOW);
    CHECK(rows[0]["can_auto"] == true);
    CHECK(rows[1]["can_auto"] == false);
}
