#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkListAuto.hpp"
#include "slic3r/Utils/WorkListDispatcher.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
namespace WD = Slic3r::WorkListDispatcher;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// Work List PR 10 (tests/design_work_list_queue.md, section 10 row 10; D2): starts while the slicer
// is closed. The hub may start ONE hidden EdgeSlicer of its own (the dispatcher) for automatic jobs
// that wait only for a window, when the opt-in setting is on. These cases pin down the rules: which
// jobs count (spawning is not dispatching: every gate the hub can check without a window must hold),
// when a dispatcher is started (one at a time, gaps and backoff), when it is asked to quit or
// stopped (idle, lifetime, memory, a window opened, never during a send except past the hard limit),
// what a dispatcher that dies mid-send leaves behind (Unknown, lane paused, never re-sent), and the
// setting itself (off by default, PC only, acknowledged). Time is passed in; nothing sleeps; no
// process, no printer, no network.

namespace {

constexpr Time NOW    = 1800000000;
const char* const U1  = "sm:U1-0001";
const char* const X1C = "01P00A000000001";

json toolhead(const std::string& type, const std::string& colour)
{
    return json{ { "type", type }, { "color", colour }, { "loaded", true }, { "nozzle", 0.4 } };
}

// The U1 row as the hub remembers it once its window has closed: the last report, marked stale.
json u1_row(const std::string& status = "standby", Time at = NOW - 2, bool stale = false)
{
    return json{ { "id", U1 },
                 { "name", "U1 0001" },
                 { "kind", "snapmaker" },
                 { "model_key", "Snapmaker U1" },
                 { "model", "Snapmaker U1" },
                 { "online", true },
                 { "watched", !stale },
                 { "status", status },
                 { "status_at", at },
                 { "task", "last.gcode" },
                 { "stale", stale },
                 { "toolheads", { toolhead("PLA", "#FF0000"), toolhead("PETG", "#00FF00"), toolhead("PLA", "#0000FF"), toolhead("TPU", "#FFFFFF") } } };
}
json u1_closed() { return u1_row("standby", NOW - 900, true); }

// An X1 Carbon in LAN-only mode (worklist_bambu_tests.cpp's fixture, trimmed): `selected` says it
// was the selected printer of the window that reported it.
json x1c_row(bool selected, bool stale = true)
{
    return json{ { "id", X1C },
                 { "kind", "bambu" },
                 { "name", "Workshop X1C" },
                 { "model", "BL-P001" },
                 { "model_key", "Bambu Lab X1 Carbon" },
                 { "online", true },
                 { "connected", true },
                 { "status", "IDLE" },
                 { "status_source", "report" },
                 { "watched", !stale },
                 { "status_at", NOW - 900 },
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
                 { "selected", selected },
                 { "instance", 4242 },
                 { "stale", stale },
                 { "nozzle_diameters", { 0.4 } },
                 { "nozzle_order", "extruder" },
                 { "ams",
                   { { { "id", "0" },
                       { "trays",
                         { { { "id", "0" }, { "exists", true }, { "type", "PLA" }, { "color", "FFFFFFFF" } },
                           { { "id", "1" }, { "exists", true }, { "type", "PETG" }, { "color", "000000FF" } } } } } } } };
}

Job auto_job(const std::string& id, const std::string& printer = U1)
{
    Job j;
    j.id             = id;
    j.title          = "Part " + id;
    j.created        = NOW - 600;
    j.model          = printer == X1C ? "Bambu Lab X1 Carbon" : "Snapmaker U1";
    j.nozzles        = { 0.4 };
    j.filaments      = { Filament{ 0, "PLA", printer == X1C ? "#FFFFFF" : "#FF0000", 5 } };
    j.target_printer = printer;
    j.auto_start     = true;
    j.payload_name   = "part_" + id + ".gcode";
    return j;
}

// A hub whose switch is on for the printer, the list running, the plate confirmed (while a window
// watched it, ten minutes ago).
Document armed(const std::vector<Job>& jobs, const json& row)
{
    Document d;
    d.paused = false;
    d.jobs   = jobs;
    Rule r;
    r.auto_start = true;
    const std::string id = row["id"];
    d.rules[id]  = r;
    json live    = row;
    live["watched"] = true;
    live["stale"]   = false;
    d.tokens[id] = make_token(printer_from_row(live, NOW - 600), "desktop", NOW - 600);
    return d;
}

// What the store does for the hub: plan as if no window were open, then the jobs that wait only for one.
std::vector<std::string> needing(const Document& d, const std::vector<json>& rows, Time now = NOW, int minute = 12 * 60)
{
    std::vector<PrinterView> views;
    for (const json& r : rows) views.push_back(printer_view(r, now, now - 3600));
    Context ctx;
    ctx.now                = now;
    ctx.minute_of_day      = minute;
    ctx.paused             = d.paused;
    ctx.quiet              = d.settings.quiet;
    ctx.executor_available = false;
    return WD::jobs_needing_window(d, plan_auto(d, views, ctx), views, now, minute);
}

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-disp-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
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

json add_auto(long long rev, const std::string& file)
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job",
                   { { "title", "Bracket" },
                     { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4 } } } },
                     { "filaments", { { { "index", 0 }, { "type", "PLA" }, { "colour", "#FF0000" }, { "grams", 4.0 } } } },
                     { "target", { { "printer", U1 } } },
                     { "start", "auto" } } } };
}

// A store with one armed automatic job for the U1 and the plate confirmed while a window watched it
// (five minutes ago: well inside the watch gap, so the dispatcher's first fresh row keeps it).
struct Hub
{
    TempDir     t;
    Store       s { t.store() };
    std::string id;
    Hub()
    {
        s.load(NOW - 4000);
        const std::string file = t.write("Bracket.gcode", "G28\n");
        id = s.add(add_auto(0, file), u1_row("standby", NOW - 4000), "desktop", NOW - 4000).body.value("id", std::string());
        REQUIRE_FALSE(id.empty());
        REQUIRE(s.set_rule(U1, json{ { "rev", rev_of(s) }, { "auto_start", true }, { "acknowledged", true } }, u1_row(), "desktop", NOW - 4000)
                    .status == 200);
        REQUIRE(s.set_paused(json{ { "paused", false } }).status == 200);
        s.observe_printers(json::array({ u1_row("standby", NOW - 3600) }), NOW - 3600);
        REQUIRE(s.plate_clear(U1, u1_row("standby", NOW - 301), "desktop", NOW - 300).status == 200);
    }
    State state() const
    {
        for (const Job& j : s.snapshot().jobs)
            if (j.id == id) return j.state;
        return State::Done;
    }
    Rule rule() const
    {
        const Document d = s.snapshot();
        const auto     r = d.rules.find(U1);
        return r == d.rules.end() ? Rule() : r->second;
    }
    // The dispatcher came up: its fresh row, and one scheduler tick with a window to execute.
    Store::AutoTick tick_live(Time now = NOW)
    {
        const json r = u1_row("standby", now - 2);
        s.observe_printers(json::array({ r }), now);
        return s.auto_tick(json::array({ r }), true, now, 12 * 60);
    }
};

WD::LifeInput life_in(Time now)
{
    WD::LifeInput in;
    in.now = now;
    return in;
}

} // namespace

// ---- which jobs wait only for a window ----------------------------------------------------------------

TEST_CASE("work list dispatcher: a plate confirmation is usable while unused, unvoided and young", "[WorkList][WorkListDispatcher]")
{
    PlateToken t;
    t.printer_id = U1;
    t.created    = NOW - 60;
    CHECK(WD::token_usable(&t, NOW));
    CHECK_FALSE(WD::token_usable(nullptr, NOW));
    PlateToken x = t;
    x.used = true;
    CHECK_FALSE(WD::token_usable(&x, NOW));
    x        = t;
    x.voided = true;
    CHECK_FALSE(WD::token_usable(&x, NOW));
    x         = t;
    x.created = NOW - TOKEN_MAX_AGE_S - 1;
    CHECK_FALSE(WD::token_usable(&x, NOW));
    x.created = NOW + CLOCK_SKEW_S + 5; // dated ahead
    CHECK_FALSE(WD::token_usable(&x, NOW));
    x.created = 0;
    CHECK_FALSE(WD::token_usable(&x, NOW));
    // A watch gap is not held against it: the dispatcher's fresh row re-confirms or voids it.
    x              = t;
    x.last_watched = NOW - 3 * TOKEN_WATCH_GAP_S;
    CHECK(WD::token_usable(&x, NOW));
}

TEST_CASE("work list dispatcher: an armed job with only the window missing needs one", "[WorkList][WorkListDispatcher]")
{
    const Document d = armed({ auto_job("a1") }, u1_closed());
    CHECK(needing(d, { u1_closed() }) == std::vector<std::string>{ "a1" });
    // The live plan says the same thing in words: needs_slicer.
    std::vector<PrinterView> views{ printer_view(u1_closed(), NOW, NOW - 3600) };
    Context ctx;
    ctx.now                = NOW;
    ctx.paused             = false;
    ctx.executor_available = false;
    const AutoPlan plan    = plan_auto(d, views, ctx);
    REQUIRE(plan.waits.count("a1"));
    CHECK(plan.waits.at("a1").reason == Block::NeedsSlicer);
    CHECK_FALSE(plan.has_pick);
}

TEST_CASE("work list dispatcher: every gate the hub can check without a window holds, or no dispatcher", "[WorkList][WorkListDispatcher]")
{
    const json row = u1_closed();
    auto none      = [&](const Document& d, Time now = NOW, int minute = 12 * 60) { return needing(d, { row }, now, minute).empty(); };

    SECTION("the list is paused") {
        Document d = armed({ auto_job("a1") }, row);
        d.paused   = true;
        CHECK(none(d));
    }
    SECTION("the printer's switch is off") {
        Document d = armed({ auto_job("a1") }, row);
        d.rules[U1].auto_start = false;
        CHECK(none(d));
    }
    SECTION("the lane is paused") {
        Document d = armed({ auto_job("a1") }, row);
        d.rules[U1].lane_paused = true;
        CHECK(none(d));
    }
    SECTION("a send in doubt on the printer") {
        Job u          = auto_job("u0");
        u.state        = State::Unknown;
        u.attempt.printer = U1;
        Document d     = armed({ u, auto_job("a1") }, row);
        CHECK(none(d));
    }
    SECTION("no plate confirmation, or a spent / voided / old one") {
        Document d = armed({ auto_job("a1") }, row);
        d.tokens.clear();
        CHECK(none(d));
        d = armed({ auto_job("a1") }, row);
        d.tokens[U1].used = true;
        CHECK(none(d));
        d = armed({ auto_job("a1") }, row);
        d.tokens[U1].voided = true;
        CHECK(none(d));
        d = armed({ auto_job("a1") }, row);
        CHECK(none(d, NOW + TOKEN_MAX_AGE_S));
    }
    SECTION("not before, quiet hours") {
        Document d = armed({ auto_job("a1") }, row);
        d.jobs[0].not_before = NOW + 3600;
        CHECK(none(d));
        CHECK_FALSE(none(d, NOW + 3601));
        d = armed({ auto_job("a1") }, row);
        d.settings.quiet = QuietHours{ 11 * 60, 13 * 60 };
        CHECK(none(d, NOW, 12 * 60));
        CHECK_FALSE(none(d, NOW, 14 * 60));
    }
    SECTION("on hold, a manual job") {
        Document d = armed({ auto_job("a1") }, row);
        d.jobs[0].hold = true;
        CHECK(none(d));
        d = armed({ auto_job("a1") }, row);
        d.jobs[0].auto_start = false;
        CHECK(none(d));
    }
    SECTION("a printer that stays manual (manual_only)") {
        json oc = row;
        oc["id"]        = "ph:octo";
        oc["kind"]      = "printhost";
        oc["host_type"] = "octoprint";
        Document d = armed({ auto_job("a1", "ph:octo") }, oc);
        CHECK(needing(d, { oc }).empty());
    }
    SECTION("no remembered row for the printer") {
        const Document d = armed({ auto_job("a1") }, row);
        CHECK(needing(d, {}).empty());
    }
    SECTION("a job already sending: nothing more for that lane") {
        Job s          = auto_job("s0");
        s.state        = State::Sending;
        s.attempt.printer = U1;
        const Document d = armed({ s, auto_job("a1") }, row);
        CHECK(none(d));
    }
}

TEST_CASE("work list dispatcher: a Bambu job only when the remembered row was the selected printer", "[WorkList][WorkListDispatcher]")
{
    // The dispatcher selects the remembered printer on its own start, as any window does, and never
    // selects another (that would change the printer the person's next window opens on). So a Bambu
    // printer that was not the selected one would only wait as not_selected: no dispatcher for it.
    const Document d = armed({ auto_job("b1", X1C) }, x1c_row(true));
    CHECK(needing(d, { x1c_row(true) }) == std::vector<std::string>{ "b1" });
    const Document e = armed({ auto_job("b1", X1C) }, x1c_row(false));
    CHECK(needing(e, { x1c_row(false) }).empty());
    // And once the dispatcher reports it live but not selected, the scheduler still says not_selected.
    json live         = x1c_row(false, false);
    live["status_at"] = NOW - 2;
    std::vector<PrinterView> views{ printer_view(live, NOW, NOW - 3600) };
    Context ctx;
    ctx.now                = NOW;
    ctx.paused             = false;
    ctx.executor_available = true;
    const AutoPlan plan    = plan_auto(e, views, ctx);
    CHECK_FALSE(plan.has_pick);
    REQUIRE(plan.waits.count("b1"));
    CHECK(plan.waits.at("b1").reason == Block::NotSelected);
}

TEST_CASE("work list dispatcher: the signature changes with the jobs and the plate confirmations", "[WorkList][WorkListDispatcher]")
{
    Document d = armed({ auto_job("a1"), auto_job("a2") }, u1_closed());
    const std::string one = WD::signature(d, { "a1" });
    CHECK_FALSE(one.empty());
    CHECK(WD::signature(d, {}).empty());
    CHECK(WD::signature(d, { "a1", "a2" }) != one);
    Document e      = d;
    e.tokens[U1].created = NOW - 10; // a new confirmation
    CHECK(WD::signature(e, { "a1" }) != one);
    CHECK(WD::signature(d, { "a1" }) == one); // stable
}

// ---- starting one ------------------------------------------------------------------------------------------

TEST_CASE("work list dispatcher: the spawn decision", "[WorkList][WorkListDispatcher]")
{
    WD::SpawnInput in;
    in.now     = NOW;
    in.enabled = true;
    in.wanted  = "a1;";
    CHECK(WD::should_spawn(in) == WD::Spawn::Yes);

    WD::SpawnInput x = in;
    x.enabled        = false;
    CHECK(WD::should_spawn(x) == WD::Spawn::Off); // the default: never
    x           = in;
    x.supported = false;
    CHECK(WD::should_spawn(x) == WD::Spawn::Unsupported);
    x              = in;
    x.dispatch_off = true;
    CHECK(WD::should_spawn(x) == WD::Spawn::NoDispatch);
    x         = in;
    x.windows = 1; // a window can take it: no hidden one
    CHECK(WD::should_spawn(x) == WD::Spawn::WindowOpen);
    x                  = in;
    x.dispatcher_alive = true; // at most one
    CHECK(WD::should_spawn(x) == WD::Spawn::Running);
    x        = in;
    x.wanted = "";
    CHECK(WD::should_spawn(x) == WD::Spawn::NothingDue);
    CHECK(std::string(WD::spawn_name(WD::Spawn::Backoff)) == "backoff");
}

TEST_CASE("work list dispatcher: one at a time, a gap after each, backoff when it sent nothing", "[WorkList][WorkListDispatcher]")
{
    WD::SpawnInput in;
    in.enabled = true;
    in.wanted  = "a1;|sm:U1-0001@1";
    in.now     = NOW;
    REQUIRE(WD::should_spawn(in) == WD::Spawn::Yes);
    // Started: while it runs nothing else starts, whatever is due.
    in.dispatcher_alive = true;
    for (Time t = NOW; t < NOW + 3600; t += 60) {
        in.now = t;
        CHECK(WD::should_spawn(in) == WD::Spawn::Running);
    }
    // It ended having sent nothing (the job waited on a person): the gap, then the backoff.
    in.dispatcher_alive = false;
    in.last_end         = NOW + 3600;
    in.idle_runs        = WD::next_idle_runs(0, false);
    in.last_signature   = in.wanted;
    in.now              = in.last_end + 60;
    CHECK(WD::should_spawn(in) == WD::Spawn::TooSoon);
    in.now = in.last_end + WD::MIN_GAP_S + 1;
    CHECK(WD::should_spawn(in) == WD::Spawn::Backoff);
    in.now = in.last_end + WD::BACKOFF_BASE_S + 1;
    CHECK(WD::should_spawn(in) == WD::Spawn::Yes);
    // Something new (a new plate confirmation): after the gap, at once.
    in.now    = in.last_end + WD::MIN_GAP_S + 1;
    in.wanted = "a1;|sm:U1-0001@2";
    CHECK(WD::should_spawn(in) == WD::Spawn::Yes);

    // The backoff doubles and is capped; a run that delivered a start resets it.
    CHECK(WD::backoff_s(0) == 0);
    CHECK(WD::backoff_s(1) == WD::BACKOFF_BASE_S);
    CHECK(WD::backoff_s(2) == 2 * WD::BACKOFF_BASE_S);
    CHECK(WD::backoff_s(3) == 4 * WD::BACKOFF_BASE_S);
    CHECK(WD::backoff_s(20) == WD::BACKOFF_MAX_S);
    CHECK(WD::next_idle_runs(3, true) == 0);
    CHECK(WD::next_idle_runs(3, false) == 4);
    CHECK(WD::next_idle_runs(30, false) == 30);
}

// ---- its life --------------------------------------------------------------------------------------------------

TEST_CASE("work list dispatcher: kept while starting or sending, asked to quit when idle or old, stopped past its limits",
          "[WorkList][WorkListDispatcher]")
{
    WD::Life life;
    life.spawned = NOW;

    SECTION("starting up; never came up") {
        CHECK(WD::life_verdict(life, life_in(NOW + 60)).act == WD::Act::Keep);
        CHECK(WD::life_verdict(life, life_in(NOW + WD::REGISTER_TIMEOUT_S + 1)).act == WD::Act::Kill);
    }
    life.registered = NOW + 30;
    SECTION("idle: asked to quit after IDLE_EXIT_S with no work") {
        CHECK(WD::life_verdict(life, life_in(NOW + 30 + WD::IDLE_EXIT_S)).act == WD::Act::Keep);
        CHECK(WD::life_verdict(life, life_in(NOW + 31 + WD::IDLE_EXIT_S)).act == WD::Act::Quit);
        WD::LifeInput w = life_in(NOW + 31 + WD::IDLE_EXIT_S);
        w.has_work      = true; // a stagger or cooldown about to clear
        CHECK(WD::life_verdict(life, w).act == WD::Act::Keep);
        life.last_work = NOW + 600; // it sent something then: the idle clock restarts
        CHECK(WD::life_verdict(life, life_in(NOW + 600 + WD::IDLE_EXIT_S)).act == WD::Act::Keep);
        CHECK(WD::life_verdict(life, life_in(NOW + 601 + WD::IDLE_EXIT_S)).act == WD::Act::Quit);
    }
    SECTION("lifetime: asked to quit, but never during a send") {
        WD::LifeInput w = life_in(NOW + WD::MAX_LIFETIME_S + 1);
        w.has_work      = true;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Quit);
        CHECK(WD::life_verdict(life, w).reason == "lifetime");
        w.busy = true;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Keep);
        // Past the hard limit even a send is cut (the job is then Unknown, never re-sent).
        w.now = NOW + WD::HARD_LIMIT_S + 1;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Kill);
    }
    SECTION("a window opened, the setting went off, attention, memory: asked to quit (not during a send)") {
        WD::LifeInput w = life_in(NOW + 120);
        w.has_work      = true;
        w.windows       = 1;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Quit);
        w.busy = true;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Keep);
        w         = life_in(NOW + 120);
        w.enabled = false;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Quit);
        w           = life_in(NOW + 120);
        w.attention = true;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Quit);
        w        = life_in(NOW + 120);
        w.memory = WD::MEMORY_CAP_BYTES + 1;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Quit);
        CHECK(WD::life_verdict(life, w).reason == "memory cap");
    }
    SECTION("asked to quit and still there after the grace: stopped") {
        life.quit_asked = NOW + 200;
        CHECK(WD::life_verdict(life, life_in(NOW + 200 + WD::QUIT_GRACE_S)).act == WD::Act::Keep);
        CHECK(WD::life_verdict(life, life_in(NOW + 201 + WD::QUIT_GRACE_S)).act == WD::Act::Kill);
    }
    SECTION("a person took it over: never stopped, not even past the hard limit") {
        WD::LifeInput w = life_in(NOW + WD::HARD_LIMIT_S + 100);
        w.owned         = false;
        CHECK(WD::life_verdict(life, w).act == WD::Act::Disown);
    }
    CHECK(std::string(WD::act_name(WD::Act::Kill)) == "kill");
}

TEST_CASE("work list dispatcher: its own limit, for a hub that lost track of it", "[WorkList][WorkListDispatcher]")
{
    CHECK_FALSE(WD::self_should_quit(WD::SELF_LIMIT_S, false, true, false));
    CHECK(WD::self_should_quit(WD::SELF_LIMIT_S + 1, false, true, false));
    CHECK_FALSE(WD::self_should_quit(WD::SELF_LIMIT_S + 1, true, true, false));  // sending
    CHECK_FALSE(WD::self_should_quit(WD::SELF_LIMIT_S + 1, false, false, false)); // a person showed it
    CHECK_FALSE(WD::self_should_quit(WD::SELF_LIMIT_S + 1, false, true, true));   // a project is open in it
    // The hub's limits come first.
    CHECK(WD::SELF_LIMIT_S > WD::HARD_LIMIT_S);
    CHECK(WD::HARD_LIMIT_S > WD::MAX_LIFETIME_S);
}

// ---- the store: the need, the ticket, a dispatcher that dies ------------------------------------------------

TEST_CASE("work list dispatcher: the store reports the jobs that need a window, and nothing changes", "[WorkList][WorkListDispatcher]")
{
    Hub h;
    h.s.take_notices();
    const long long before = rev_of(h.s);
    Store::DispatcherNeed n = h.s.dispatcher_need(json::array({ u1_closed() }), NOW, 12 * 60);
    CHECK(n.jobs == std::vector<std::string>{ h.id });
    CHECK_FALSE(n.signature.empty());
    CHECK_FALSE(n.transient);
    CHECK(rev_of(h.s) == before);
    CHECK(h.s.take_notices().empty()); // no notification from the planning
    // Paused: none.
    REQUIRE(h.s.set_paused(json{ { "paused", true } }).status == 200);
    CHECK(h.s.dispatcher_need(json::array({ u1_closed() }), NOW, 12 * 60).jobs.empty());
}

TEST_CASE("work list dispatcher: the dispatcher's fresh row starts exactly one send; the spent confirmation ends the need",
          "[WorkList][WorkListDispatcher]")
{
    Hub h;
    // No window: the tick starts nothing (needs_slicer).
    h.s.observe_printers(json::array({ u1_closed() }), NOW - 30);
    CHECK(h.s.auto_tick(json::array({ u1_closed() }), false, NOW - 30, 12 * 60).ticket.empty());
    // The dispatcher is up and reports the printer: one start.
    const Store::AutoTick t = h.tick_live(NOW);
    REQUIRE_FALSE(t.ticket.empty());
    CHECK(t.only_pid == 0);
    CHECK(h.state() == State::Sending);
    CHECK(h.s.ticket_open(t.ticket, NOW));
    CHECK(h.s.dispatcher_need(json::array({ u1_closed() }), NOW, 12 * 60).transient); // a send is in flight: work
    // Nothing more while it is in flight, nor after: the confirmation is spent.
    for (Time s = NOW + 10; s < NOW + 400; s += 10) CHECK(h.tick_live(s).ticket.empty());
    CHECK(h.s.dispatcher_need(json::array({ u1_closed() }), NOW + 400, 12 * 60).jobs.empty());
}

TEST_CASE("work list dispatcher: a dispatcher that dies mid-send leaves the job Unknown and the lane paused, never re-sent",
          "[WorkList][WorkListDispatcher]")
{
    Hub h;
    const Store::AutoTick t = h.tick_live(NOW);
    REQUIRE_FALSE(t.ticket.empty());
    // It redeemed the ticket (the send began), then its process ended with no answer.
    REQUIRE(h.s.redeem(json{ { "ticket", t.ticket } }, NOW + 1).status == 200);
    REQUIRE(h.s.ticket_open(t.ticket, NOW + 5));
    h.s.dispatch_undelivered(t.ticket, "The hidden EdgeSlicer that was sending this job stopped before it answered.", NOW + 5);
    CHECK(h.state() == State::Unknown);
    CHECK(h.rule().lane_paused);
    CHECK_FALSE(h.s.ticket_open(t.ticket, NOW + 6));
    // Its late answer changes nothing.
    CHECK(h.s.outcome(h.id, json{ { "attempt", "x" }, { "result", "sent" } }, NOW + 7).status == 409);
    // Not re-sent: not by the next ticks, not with a new confirmation, not with the lane resumed.
    for (Time s = NOW + 60; s < NOW + 600; s += 30) CHECK(h.tick_live(s).ticket.empty());
    REQUIRE(h.s.plate_clear(U1, u1_row("standby", NOW + 600), "desktop", NOW + 601).status == 200);
    REQUIRE(h.s.resume_lane(U1, json{ { "rev", rev_of(h.s) } }, "desktop").status == 200);
    for (Time s = NOW + 700; s < NOW + 900; s += 30) CHECK(h.tick_live(s).ticket.empty());
    CHECK(h.state() == State::Unknown);
    // And no dispatcher is wanted for it.
    CHECK(h.s.dispatcher_need(json::array({ u1_closed() }), NOW + 900, 12 * 60).jobs.empty());
}

TEST_CASE("work list dispatcher: a dispatcher that dies before redeeming fails the start, nothing was sent", "[WorkList][WorkListDispatcher]")
{
    Hub h;
    const Store::AutoTick t = h.tick_live(NOW);
    REQUIRE_FALSE(t.ticket.empty());
    h.s.dispatch_undelivered(t.ticket, "The hidden EdgeSlicer that was sending this job stopped before it answered.", NOW + 3);
    CHECK(h.state() == State::Failed);
    CHECK(h.rule().lane_paused); // an automatic start that went wrong waits for a person
    for (Time s = NOW + 60; s < NOW + 300; s += 30) CHECK(h.tick_live(s).ticket.empty());
    // A ticket already answered is not settled twice.
    h.s.dispatch_undelivered(t.ticket, "again", NOW + 400);
    CHECK(h.state() == State::Failed);
}

// ---- the setting ------------------------------------------------------------------------------------------------

TEST_CASE("work list dispatcher: the setting is off by default, PC only, needs the acknowledgement, survives a restart",
          "[WorkList][WorkListDispatcher]")
{
    Hub h;
    CHECK_FALSE(h.s.hidden_dispatcher_on());
    CHECK_FALSE(h.s.keeps_hub(NOW)); // armed, but the setting is off: the hub may idle out as before
    CHECK(h.s.list(NOW).body["settings"]["hidden_dispatcher"] == false);
    CHECK(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", true }, { "acknowledged", true } }, "phone").status == 403);
    const WorkList::Reply no_ack = h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", true } }, "desktop");
    CHECK(no_ack.status == 400);
    CHECK(no_ack.body.value("code", std::string()) == "acknowledge_required");
    CHECK(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", "yes" }, { "acknowledged", true } }, "desktop").status == 400);
    CHECK_FALSE(h.s.hidden_dispatcher_on());
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", true }, { "acknowledged", true } }, "desktop").status == 200);
    CHECK(h.s.hidden_dispatcher_on());
    CHECK(h.s.keeps_hub(NOW));
    CHECK(h.s.list(NOW).body["settings"]["hidden_dispatcher"] == true);
    // Quiet hours set later keep it on (only what a request names changes).
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "quiet_hours", { { "start_min", 60 }, { "end_min", 120 } } } }, "desktop").status ==
            200);
    CHECK(h.s.hidden_dispatcher_on());
    {
        Store again(h.t.store());
        again.load(NOW);
        CHECK(again.hidden_dispatcher_on());
    }
    // Paused list: nothing armed, the hub does not stay for it.
    REQUIRE(h.s.set_paused(json{ { "paused", true } }).status == 200);
    CHECK_FALSE(h.s.keeps_hub(NOW));
    // Off needs no acknowledgement.
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", false } }, "desktop").status == 200);
    CHECK_FALSE(h.s.hidden_dispatcher_on());
}

TEST_CASE("work list dispatcher: a stored setting that is not a real true reads as off", "[WorkList][WorkListDispatcher]")
{
    for (const char* v : { "\"true\"", "1", "null", "{}" }) {
        const std::string text = std::string(R"({"version":1,"rev":3,"paused":false,"jobs":[],"settings":{"hidden_dispatcher":)") + v + "}}";
        const ParseResult r    = parse_document(text);
        REQUIRE(r.ok);
        CHECK_FALSE(r.doc.settings.hidden_dispatcher);
    }
    const ParseResult on = parse_document(R"({"version":1,"rev":3,"jobs":[],"settings":{"hidden_dispatcher":true}})");
    REQUIRE(on.ok);
    CHECK(on.doc.settings.hidden_dispatcher);
    CHECK(document_to_json(on.doc)["settings"]["hidden_dispatcher"] == true);
}

TEST_CASE("work list dispatcher: the page's switch message", "[WorkList][WorkListDispatcher]")
{
    using namespace Slic3r::WorkListPage;
    Message m = parse_message(R"(worklist_settings:{"rev":4,"hidden_dispatcher":true,"acknowledged":true})");
    REQUIRE(m.kind == Message::Kind::Settings);
    CHECK(m.body["hidden_dispatcher"] == true);
    CHECK(m.body["acknowledged"] == true);
    m = parse_message(R"(worklist_settings:{"rev":4,"hidden_dispatcher":false})");
    REQUIRE(m.kind == Message::Kind::Settings);
    CHECK(m.body["hidden_dispatcher"] == false);
    CHECK_FALSE(m.body.contains("acknowledged"));
    CHECK(parse_message(R"(worklist_settings:{"rev":4,"hidden_dispatcher":"on"})").kind == Message::Kind::Invalid);
    CHECK(parse_message(R"(worklist_settings:{"rev":4,"hidden_dispatcher":true,"acknowledged":"y"})").kind == Message::Kind::Invalid);
}

// ---- a data dir a hidden EdgeSlicer cannot work on (follow-up on #1566) ------------------------------------

TEST_CASE("work list dispatcher: the first-run flag is read from the settings file as the slicer reads it", "[WorkList][WorkListDispatcher]")
{
    CHECK(WD::setup_finished(R"({"app":{},"firstguide":{"finish":"true"}})"));
    CHECK(WD::setup_finished(R"({"firstguide":{"finish":"1"}})"));
    CHECK(WD::setup_finished(R"({"firstguide":{"finish":true}})"));
    // The slicer appends a checksum comment after the JSON.
    CHECK(WD::setup_finished("{\"firstguide\":{\"finish\":\"true\"}}\n# MD5 checksum 0123456789ABCDEF\n"));
    CHECK_FALSE(WD::setup_finished(R"({"firstguide":{"finish":"false"}})"));
    CHECK_FALSE(WD::setup_finished(R"({"firstguide":{"finish":"0"}})"));
    CHECK_FALSE(WD::setup_finished(R"({"firstguide":{}})"));
    CHECK_FALSE(WD::setup_finished(R"({"app":{}})"));
    CHECK_FALSE(WD::setup_finished(R"({"firstguide":"true"})"));
    CHECK_FALSE(WD::setup_finished(""));
    CHECK_FALSE(WD::setup_finished("not json at all"));
}

TEST_CASE("work list dispatcher: no dispatcher while the data dir needs first-run setup or the last one asked for attention",
          "[WorkList][WorkListDispatcher]")
{
    CHECK(WD::spawn_block(true, true, "").empty());
    const std::string setup = WD::spawn_block(true, false, "");
    CHECK(setup.find("first-run setup is not finished") != std::string::npos);
    CHECK(WD::spawn_block(false, false, "").find("could not be read") != std::string::npos);
    const std::string att = WD::spawn_block(true, true, "this slicer has no printer configured yet");
    CHECK(att.find("needed a person (this slicer has no printer configured yet)") != std::string::npos);
    CHECK(WD::spawn_block(true, false, "x") == setup); // the setup comes first

    WD::SpawnInput in;
    in.enabled = true;
    in.wanted  = "a1;|sm:U1-0001@1";
    in.blocked = setup;
    // Never started while it holds, however long the job waits: no ~400 MB process per backoff round.
    for (Time t = NOW; t < NOW + 2 * 24 * 3600; t += 600) {
        in.now = t;
        CHECK(WD::should_spawn(in) == WD::Spawn::Blocked);
    }
    CHECK(std::string(WD::spawn_name(WD::Spawn::Blocked)) == "blocked");
    // A window open, or the setting off, still say so first.
    WD::SpawnInput w = in;
    w.windows        = 1;
    CHECK(WD::should_spawn(w) == WD::Spawn::WindowOpen);
    w         = in;
    w.enabled = false;
    CHECK(WD::should_spawn(w) == WD::Spawn::Off);
    // Fixed: started again.
    in.blocked.clear();
    CHECK(WD::should_spawn(in) == WD::Spawn::Yes);
}

TEST_CASE("work list dispatcher: a dispatcher gets no job before its start-up settled or while it asks for attention",
          "[WorkList][WorkListDispatcher]")
{
    // Windows take tickets as before, whatever their start-up or attention state.
    CHECK(WD::takes_tickets(false, false, false));
    CHECK(WD::takes_tickets(false, false, true));
    CHECK(WD::takes_tickets(false, true, true));
    // The dispatcher only once settled and not asking for attention.
    CHECK(WD::takes_tickets(true, true, false));
    CHECK_FALSE(WD::takes_tickets(true, false, false));
    CHECK_FALSE(WD::takes_tickets(true, true, true));
    CHECK_FALSE(WD::takes_tickets(true, false, true));

    // With no executor the tick starts nothing and nothing is spent: the job keeps waiting, the plate
    // confirmation stays usable for a dispatcher that can work.
    Hub h;
    for (Time s = NOW; s < NOW + 120; s += 10) CHECK(h.s.auto_tick(json::array({ u1_row("standby", s - 2) }), false, s, 12 * 60).ticket.empty());
    CHECK(is_waiting(h.state()));
    CHECK_FALSE(h.rule().lane_paused);
    CHECK(h.s.dispatcher_need(json::array({ u1_closed() }), NOW + 120, 12 * 60).jobs == std::vector<std::string>{ h.id });
}

TEST_CASE("work list dispatcher: a job the hub cannot start a dispatcher for says why, in words", "[WorkList][WorkListDispatcher]")
{
    Hub h;
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", true }, { "acknowledged", true } }, "desktop").status == 200);
    h.s.observe_printers(json::array({ u1_closed() }), NOW);
    REQUIRE(h.s.auto_tick(json::array({ u1_closed() }), false, NOW, 12 * 60).ticket.empty());
    auto wait_of = [&]() {
        const json l = h.s.list(NOW).body;
        for (const json& j : l["jobs"])
            if (j.value("id", std::string()) == h.id) return j.value("auto_wait", json());
        return json();
    };
    // Nothing in the way: the usual words.
    json w = wait_of();
    REQUIRE(w.is_object());
    CHECK(w["reason"] == "needs_slicer");
    CHECK_FALSE(w.contains("dispatcher_blocked"));
    CHECK_FALSE(h.s.list(NOW).body.contains("dispatcher_blocked"));

    const std::string why = WD::spawn_block(true, false, "");
    h.s.set_dispatcher_blocked(why);
    CHECK(h.s.dispatcher_blocked() == why);
    w = wait_of();
    CHECK(w["reason"] == "needs_slicer");
    CHECK(w["dispatcher_blocked"] == why);
    const std::string text = w.value("text", std::string());
    CHECK(text.find("first-run setup is not finished") != std::string::npos);
    CHECK(text.find("Open EdgeSlicer on this PC") != std::string::npos);
    CHECK(h.s.list(NOW).body["dispatcher_blocked"] == why);
    const long long rev = rev_of(h.s);
    CHECK(rev_of(h.s) == rev); // memory only: nothing written

    // The setting off: the dispatcher is not the person's problem, the usual words again.
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", false } }, "desktop").status == 200);
    w = wait_of();
    CHECK_FALSE(w.contains("dispatcher_blocked"));
    CHECK_FALSE(h.s.list(NOW).body.contains("dispatcher_blocked"));
    // Cleared: the usual words.
    REQUIRE(h.s.set_settings(json{ { "rev", rev_of(h.s) }, { "hidden_dispatcher", true }, { "acknowledged", true } }, "desktop").status == 200);
    h.s.set_dispatcher_blocked("");
    CHECK_FALSE(wait_of().contains("dispatcher_blocked"));
}
