#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkList.hpp"

#include <functional>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json = nlohmann::json;

// The Work List's pure rules (tests/design_work_list_queue.md, PR 1): states and transitions, the
// start decision, plate-clear tokens, order and lanes, the stored document, revisions and caps.

namespace {

constexpr Time NOW = 1800000000; // 2027-01-15

Printer u1(const std::string& id = "sm:U1-0001")
{
    Printer p;
    p.id          = id;
    p.kind        = "snapmaker";
    p.model       = "Snapmaker U1";
    p.watched     = true;
    p.online      = true;
    p.state       = "idle";
    p.state_since = NOW - 3600;
    p.status_at   = NOW - 5;
    p.job         = "last.gcode";
    p.nozzles     = { 0.4 };
    return p;
}

Job job(const std::string& id, const std::string& printer = "sm:U1-0001")
{
    Job j;
    j.id             = id;
    j.created        = NOW - 600;
    j.title          = "Part " + id;
    j.model          = "Snapmaker U1";
    j.nozzles        = { 0.4 };
    j.filaments      = { Filament{ 0, "PLA", "#FFFFFF", 10 } };
    j.target_printer = printer;
    j.auto_start     = true;
    return j;
}

Job pool_job(const std::string& id, const std::string& model = "Snapmaker U1")
{
    Job j          = job(id, "");
    j.target_model = model;
    return j;
}

struct Scene
{
    Job        j    = job("j1");
    Printer    p    = u1();
    Rule       rule = [] { Rule r; r.auto_start = true; return r; }();
    PlateToken token;
    bool       has_token = true;
    Compat     compat    = { Check::Ok, Check::Ok };
    Context    ctx       = [] { Context c; c.now = NOW; c.paused = false; c.minute_of_day = 12 * 60; return c; }();
    Scene() { token = make_token(p, "desktop", NOW - 100); }
    Decision run(Trigger t = Trigger::Auto) const { return decide(j, p, rule, has_token ? &token : nullptr, compat, ctx, t); }
};

} // namespace

TEST_CASE("work list: state names round-trip, unknown names fail closed", "[WorkList]")
{
    for (State s : { State::Queued, State::Blocked, State::Ready, State::Sending, State::Printing, State::Done, State::Failed,
                     State::Cancelled, State::HandedOff, State::Unknown })
        CHECK(state_from_name(state_name(s)) == s);
    CHECK(state_from_name("teleporting") == State::Unknown);
    CHECK(state_from_name("") == State::Unknown);
    CHECK(block_from_name("printer_busy") == Block::PrinterBusy);
    CHECK(block_from_name("from_the_future") == Block::NeedsAttention);
    CHECK(std::string(block_name(Block::PlateNotCleared)) == "plate_not_cleared");
}

TEST_CASE("work list: transitions", "[WorkList]")
{
    CHECK(can_transition(State::Queued, State::Ready));
    CHECK(can_transition(State::Blocked, State::Queued));
    CHECK(can_transition(State::Ready, State::Sending));
    CHECK(can_transition(State::Sending, State::Printing));
    CHECK(can_transition(State::Sending, State::Unknown));
    CHECK(can_transition(State::Printing, State::Done));
    CHECK(can_transition(State::Failed, State::Queued));
    CHECK(can_transition(State::Unknown, State::Done));
    // Never back from Sending to a waiting state: an interrupted send needs a person. (PR 12: only
    // Event::SendReturned does it, snapmaker_cloud_route_tests.cpp.)
    CHECK_FALSE(can_transition(State::Sending, State::Queued));
    CHECK_FALSE(can_transition(State::Sending, State::Ready));
    CHECK_FALSE(can_transition(State::Unknown, State::Sending));
    CHECK_FALSE(can_transition(State::Printing, State::Sending));
    CHECK_FALSE(can_transition(State::Done, State::Queued));
    CHECK_FALSE(can_transition(State::HandedOff, State::Queued));
    CHECK_FALSE(can_transition(State::Queued, State::Printing));
    CHECK_FALSE(can_transition(State::Queued, State::Done));

    CHECK(keeps_payload(State::Failed));
    CHECK(keeps_payload(State::Unknown));
    CHECK_FALSE(keeps_payload(State::Done));
    CHECK_FALSE(keeps_payload(State::HandedOff));
}

TEST_CASE("work list: the event machine", "[WorkList]")
{
    Job j = job("a");
    EventArgs a;
    a.now = NOW;

    a.decision = Decision::no(Block::PlateNotCleared);
    REQUIRE(apply(j, Event::Evaluate, a));
    CHECK(j.state == State::Blocked);
    CHECK(j.block_reason == Block::PlateNotCleared);
    a.decision = Decision::no(Block::OnHold);
    REQUIRE(apply(j, Event::Evaluate, a));
    CHECK(j.state == State::Queued);
    a.decision = Decision::go();
    REQUIRE(apply(j, Event::Evaluate, a));
    CHECK(j.state == State::Ready);

    // A dispatch needs an attempt id and a printer.
    CHECK_FALSE(apply(j, Event::Dispatch, a));
    a.attempt.id      = "att1";
    a.attempt.printer = "sm:U1-0001";
    REQUIRE(apply(j, Event::Dispatch, a));
    CHECK(j.state == State::Sending);
    CHECK(j.attempt.started_at == NOW);
    // Evaluate never touches a job that left the waiting states.
    CHECK_FALSE(apply(j, Event::Evaluate, a));
    CHECK_FALSE(apply(j, Event::UserCancel, a));
    CHECK_FALSE(apply(j, Event::Requeue, a));

    SECTION("lost send -> Unknown -> a person says it printed")
    {
        REQUIRE(apply(j, Event::SendLost, a));
        CHECK(j.state == State::Unknown);
        CHECK_FALSE(apply(j, Event::Dispatch, a));
        REQUIRE(apply(j, Event::ResolvedPrinted, a));
        CHECK(j.state == State::Done);
        CHECK_FALSE(apply(j, Event::Requeue, a));
    }
    SECTION("sent, printed, finished")
    {
        REQUIRE(apply(j, Event::SendOk, a));
        CHECK(j.state == State::Printing);
        REQUIRE(apply(j, Event::PrinterFinished, a));
        CHECK(j.state == State::Done);
        CHECK(j.finished_at == NOW);
    }
    SECTION("upload failed -> Failed -> queued again with a clean attempt")
    {
        REQUIRE(apply(j, Event::SendFailed, a));
        CHECK(j.state == State::Failed);
        REQUIRE(apply(j, Event::Requeue, a));
        CHECK(j.state == State::Queued);
        CHECK(j.attempt.id.empty());
        CHECK(j.finished_at == 0);
    }
    SECTION("printer cancelled")
    {
        REQUIRE(apply(j, Event::SendOk, a));
        REQUIRE(apply(j, Event::PrinterCancelled, a));
        CHECK(j.state == State::Cancelled);
    }
}

TEST_CASE("work list: waiting jobs can be cancelled or handed off", "[WorkList]")
{
    Job j = job("b");
    REQUIRE(apply(j, Event::HandOff, EventArgs{}));
    CHECK(j.state == State::HandedOff);
    CHECK(is_terminal(j.state));
    Job k = job("c");
    REQUIRE(apply(k, Event::UserCancel, EventArgs{}));
    CHECK(k.state == State::Cancelled);
}

TEST_CASE("work list: decide - everything holds -> Start", "[WorkList]")
{
    Scene s;
    const Decision d = s.run();
    CHECK(d.start);
    CHECK(d.reason == Block::None);
}

TEST_CASE("work list: decide - each rule alone blocks an automatic start", "[WorkList]")
{
    struct Row
    {
        const char*                 what;
        std::function<void(Scene&)> change;
        Block                       expect;
    };
    const std::vector<Row> rows = {
        { "job not waiting", [](Scene& s) { s.j.state = State::Printing; }, Block::NeedsAttention },
        { "job on hold", [](Scene& s) { s.j.hold = true; }, Block::OnHold },
        { "job for another printer", [](Scene& s) { s.j.target_printer = "sm:U1-0002"; }, Block::NeedsAttention },
        { "file for another model", [](Scene& s) { s.j.model = "Snapmaker J1"; }, Block::ModelMismatch },
        { "work list paused", [](Scene& s) { s.ctx.paused = true; }, Block::WorkListPaused },
        { "job start rule manual", [](Scene& s) { s.j.auto_start = false; }, Block::ManualStart },
        { "printer auto-start off", [](Scene& s) { s.rule.auto_start = false; }, Block::AutoStartOff },
        { "type cannot auto-start", [](Scene& s) { s.p.kind = "printhost"; s.p.host_type = "octoprint"; s.p.id = "ph:octo"; s.j.target_printer = "ph:octo"; s.token = make_token(s.p, "desktop", NOW - 100); }, Block::ManualOnly },
        { "lane paused after a failure", [](Scene& s) { s.rule.lane_paused = true; }, Block::LanePaused },
        { "no slicer to execute", [](Scene& s) { s.ctx.executor_available = false; }, Block::NeedsSlicer },
        { "offline", [](Scene& s) { s.p.online = false; }, Block::PrinterOffline },
        { "unwatched", [](Scene& s) { s.p.watched = false; }, Block::StatusUnknown },
        { "stale status", [](Scene& s) { s.p.status_at = NOW - 31; }, Block::StatusUnknown },
        { "status never read", [](Scene& s) { s.p.status_at = 0; }, Block::StatusUnknown },
        { "status from the future", [](Scene& s) { s.p.status_at = NOW + 3600; }, Block::StatusUnknown },
        { "printing", [](Scene& s) { s.p.state = "printing"; }, Block::PrinterBusy },
        { "paused", [](Scene& s) { s.p.state = "paused"; }, Block::PrinterBusy },
        { "preparing", [](Scene& s) { s.p.state = "preparing"; }, Block::PrinterBusy },
        { "unknown state word", [](Scene& s) { s.p.state = ""; }, Block::StatusUnknown },
        { "failed with an open error", [](Scene& s) { s.p.state = "failed"; s.p.has_error = true; s.token = make_token(s.p, "desktop", NOW - 100); }, Block::PrinterBusy },
        { "nozzle diameter differs", [](Scene& s) { s.p.nozzles = { 0.6 }; }, Block::NozzleMismatch },
        { "nozzle type differs", [](Scene& s) { s.compat.nozzle = Check::Mismatch; }, Block::NozzleMismatch },
        { "filament differs", [](Scene& s) { s.compat.filament = Check::Mismatch; }, Block::FilamentMismatch },
        { "filament not checked", [](Scene& s) { s.compat.filament = Check::NotChecked; }, Block::FilamentNotChecked },
        { "not before", [](Scene& s) { s.j.not_before = NOW + 60; }, Block::NotBefore },
        { "quiet hours", [](Scene& s) { s.ctx.quiet = { 11 * 60, 13 * 60 }; }, Block::QuietHours },
        { "just finished", [](Scene& s) { s.p.state = "finished"; s.p.state_since = NOW - 30; s.token = make_token(s.p, "desktop", NOW - 10); }, Block::Cooldown },
        { "finished, time unknown", [](Scene& s) { s.p.state = "finished"; s.p.state_since = 0; s.token = make_token(s.p, "desktop", NOW - 10); }, Block::Cooldown },
        { "no plate token", [](Scene& s) { s.has_token = false; }, Block::PlateNotCleared },
        { "token used", [](Scene& s) { s.token.used = true; }, Block::PlateNotCleared },
        { "another dispatch running", [](Scene& s) { s.ctx.dispatch_running = true; }, Block::DispatchBusy },
        { "stagger", [](Scene& s) { s.ctx.last_start_at = NOW - 10; }, Block::Stagger },
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.what)
        {
            Scene s;
            r.change(s);
            const Decision d = s.run(Trigger::Auto);
            CHECK_FALSE(d.start);
            CHECK(std::string(block_name(d.reason)) == block_name(r.expect));
        }
    }
}

TEST_CASE("work list: decide - a manual Start skips the automatic-only rules, not the safety ones", "[WorkList]")
{
    {
        Scene s;
        s.ctx.paused      = true;
        s.j.auto_start    = false;
        s.rule.auto_start = false;
        s.j.not_before    = NOW + 3600;
        s.ctx.quiet       = { 0, 1439 };
        s.ctx.last_start_at = NOW - 1;
        s.compat.filament = Check::NotChecked; // the mapping sheet is in front of the person
        CHECK(s.run(Trigger::Manual).start);
    }
    {
        Scene s;
        s.p.state = "printing";
        CHECK(s.run(Trigger::Manual).reason == Block::PrinterBusy);
    }
    {
        Scene s;
        s.p.watched = false;
        CHECK(s.run(Trigger::Manual).reason == Block::StatusUnknown);
    }
    {
        Scene s;
        s.compat.filament = Check::Mismatch;
        CHECK(s.run(Trigger::Manual).reason == Block::FilamentMismatch);
    }
    {
        Scene s;
        s.has_token = false;
        CHECK(s.run(Trigger::Manual).reason == Block::PlateNotCleared);
    }
    {
        Scene s;
        s.rule.lane_paused = true;
        CHECK(s.run(Trigger::Manual).reason == Block::LanePaused);
    }
    {
        // A file whose model could not be read: a person may start it on its one named printer,
        // the scheduler never.
        Scene s;
        s.j.model = "";
        CHECK(s.run(Trigger::Manual).start);
        CHECK(s.run(Trigger::Auto).reason == Block::ModelMismatch);
    }
    {
        // A Bambu printer with no LAN route: Export / Hand off only, never a send (D11).
        Scene s;
        s.p.kind         = "bambu";
        s.p.id           = "01P00A123456789";
        s.j.target_printer = s.p.id;
        s.token          = make_token(s.p, "desktop", NOW - 100);
        s.p.bambu_lan_route = false;
        CHECK(s.run(Trigger::Manual).reason == Block::ManualOnly);
        s.p.bambu_lan_route = true;
        CHECK(s.run(Trigger::Manual).start);
    }
}

TEST_CASE("work list: rows - hard-coded online and unknown words are never idle", "[WorkList]")
{
    // A print-host device before describe_hosts answered (RemoteSend::list_hosts).
    const json row = { { "id", "ph:abc" }, { "kind", "printhost" }, { "host_type", "moonraker" }, { "online", true },
                       { "status", "unknown" }, { "model", "Qidi Plus4" } };
    const Printer p = printer_from_row(row, NOW);
    CHECK(p.online);
    CHECK_FALSE(p.watched);
    CHECK(p.state.empty());
    CHECK(p.status_at == 0);
    Scene s;
    s.p                = p;
    s.j.target_printer = "ph:abc";
    s.j.model          = "Qidi Plus4";
    CHECK(s.run(Trigger::Manual).reason == Block::StatusUnknown);

    CHECK(normalise_state("RUNNING") == "printing");
    CHECK(normalise_state("FINISH") == "finished");
    CHECK(normalise_state("standby") == "idle");
    CHECK(normalise_state("complete") == "finished");
    CHECK(normalise_state("IDLE") == "idle");
    CHECK(normalise_state("offline").empty());
    CHECK(normalise_state("INIT").empty()); // RemoteEvents calls this idle; the Work List does not
    CHECK(normalise_state("unknown").empty());
}

TEST_CASE("work list: rows - Bambu freshness comes from the printer's own push", "[WorkList]")
{
    json row = { { "id", "01P00A123456789" }, { "kind", "bambu" }, { "model", "C12" }, { "online", true }, { "watched", true },
                 { "status", "IDLE" }, { "status_source", "report" }, { "report_age_s", 4 }, { "lan_mode", true } };
    Printer p = printer_from_row(row, NOW);
    CHECK(p.watched);
    CHECK(p.status_at == NOW - 4);
    CHECK(p.bambu_lan_route);
    CHECK(capability(p).can_auto);

    row["status_source"] = "cloud_list";
    p                    = printer_from_row(row, NOW);
    CHECK_FALSE(p.watched);

    row["status_source"] = "report";
    row["report_age_s"]  = -1;
    p                    = printer_from_row(row, NOW);
    CHECK(p.status_at == 0);

    row["lan_mode"] = false;
    p               = printer_from_row(row, NOW);
    CHECK_FALSE(p.bambu_lan_route);
    CHECK(capability(p).can_target);
    CHECK_FALSE(capability(p).can_send);
    row["access_code_set"] = true;
    row["sdcard"]          = true;
    CHECK(printer_from_row(row, NOW).bambu_lan_route);

    // A row with no `watched` field (older instance) is not watched.
    json bare = { { "id", "sm:X" }, { "kind", "snapmaker" }, { "online", true }, { "status", "standby" }, { "status_at", NOW } };
    CHECK_FALSE(printer_from_row(bare, NOW).watched);
}

TEST_CASE("work list: targets and capabilities", "[WorkList]")
{
    CHECK(valid_target_id("01P00A123456789"));
    CHECK(valid_target_id("sm:U1-0042"));
    CHECK(valid_target_id("ph:abc_1.2"));
    CHECK_FALSE(valid_target_id("host"));
    CHECK_FALSE(valid_target_id("connect"));
    CHECK_FALSE(valid_target_id("sm:"));
    CHECK_FALSE(valid_target_id("ph:a b"));
    CHECK_FALSE(valid_target_id("ph:a/b"));
    CHECK_FALSE(valid_target_id("x:y"));
    CHECK_FALSE(valid_target_id(""));
    CHECK(valid_job_id("j_1-a"));
    CHECK_FALSE(valid_job_id(""));
    CHECK_FALSE(valid_job_id("../x"));
    CHECK_FALSE(valid_job_id(std::string(65, 'a')));

    Printer p = u1();
    CHECK(capability(p).can_auto);
    p.kind = "printhost";
    p.id   = "ph:x";
    for (const char* t : { "moonraker", "elegoolink" }) {
        p.host_type = t;
        CHECK(capability(p).can_auto);
    }
    for (const char* t : { "octoprint", "duet", "repetier", "prusalink", "crealityprint", "flashforge" }) {
        p.host_type = t;
        CHECK(capability(p).can_send);
        CHECK_FALSE(capability(p).can_auto);
    }
    for (const char* t : { "simplyprint", "obico", "flashair", "" }) {
        p.host_type = t;
        CHECK_FALSE(capability(p).can_target);
    }
    p.kind = "connect";
    p.id   = "connect";
    CHECK_FALSE(capability(p).can_target);
}

TEST_CASE("work list: plate token - one print per confirmation", "[WorkList]")
{
    Printer p = u1();
    REQUIRE(can_confirm_plate(p));
    PlateToken t = make_token(p, "phone", NOW);
    CHECK(t.by == "phone");
    CHECK(check_token(&t, p, NOW + 5) == TokenVerdict::Valid);
    CHECK(check_token(nullptr, p, NOW) == TokenVerdict::Missing);
    Printer other = u1("sm:U1-0002");
    CHECK(check_token(&t, other, NOW) == TokenVerdict::Missing);

    SECTION("used once")
    {
        t.used = true;
        CHECK(check_token(&t, p, NOW + 5) == TokenVerdict::Used);
    }
    SECTION("any observed print voids it, wherever it was started")
    {
        Printer busy = p;
        busy.state   = "printing";
        busy.job     = "someone_else.gcode";
        observe(t, busy, NOW + 10);
        CHECK(t.voided);
        CHECK(t.void_reason == "print_observed");
        // ... even after the printer is idle again with the same last job name.
        observe(t, p, NOW + 20);
        CHECK(check_token(&t, p, NOW + 20) == TokenVerdict::Voided);
    }
    SECTION("a changed last-job snapshot voids it")
    {
        Printer changed = p;
        changed.job     = "other.gcode";
        changed.state   = "finished";
        CHECK(check_token(&t, changed, NOW + 10) == TokenVerdict::SnapshotChanged);
        observe(t, changed, NOW + 10);
        CHECK(t.voided);
    }
    SECTION("24 h")
    {
        CHECK(check_token(&t, p, NOW + TOKEN_MAX_AGE_S + 1) == TokenVerdict::Expired);
    }
    SECTION("dated in the future")
    {
        PlateToken f = make_token(p, "desktop", NOW + 3600);
        CHECK(check_token(&f, p, NOW) == TokenVerdict::FutureDated);
        PlateToken z = make_token(p, "desktop", 0);
        CHECK(check_token(&z, p, NOW) == TokenVerdict::FutureDated);
    }
    SECTION("an unwatched gap over 10 minutes cannot be re-confirmed by name and state")
    {
        Printer dark = p;
        dark.watched = false;
        observe(t, dark, NOW + 60); // nothing known: no refresh
        CHECK(check_token(&t, dark, NOW + TOKEN_WATCH_GAP_S + 30) == TokenVerdict::WatchGap);
        // Watched again with the same name and state: the same file may have printed meanwhile.
        CHECK(check_token(&t, p, NOW + TOKEN_WATCH_GAP_S + 30) == TokenVerdict::WatchGap);
        observe(t, p, NOW + TOKEN_WATCH_GAP_S + 30);
        CHECK(t.voided);
        CHECK(t.void_reason == "watch_gap");
    }
    SECTION("a printer job id bridges the gap")
    {
        Printer withid = p;
        withid.job_id  = "9876";
        PlateToken k   = make_token(withid, "desktop", NOW);
        CHECK(check_token(&k, withid, NOW + TOKEN_WATCH_GAP_S + 30) == TokenVerdict::Valid);
        observe(k, withid, NOW + TOKEN_WATCH_GAP_S + 30);
        CHECK_FALSE(k.voided);
        CHECK(k.last_watched == NOW + TOKEN_WATCH_GAP_S + 30);
        // "0" is no id at all.
        withid.job_id = "0";
        PlateToken z  = make_token(withid, "desktop", NOW);
        CHECK(check_token(&z, withid, NOW + TOKEN_WATCH_GAP_S + 30) == TokenVerdict::WatchGap);
    }
    SECTION("watched and unchanged keeps it alive")
    {
        observe(t, p, NOW + 300);
        observe(t, p, NOW + 600);
        observe(t, p, NOW + 900);
        CHECK_FALSE(t.voided);
        CHECK(check_token(&t, p, NOW + 1000) == TokenVerdict::Valid);
    }
}

TEST_CASE("work list: plate clear is offered only on an idle or finished watched printer", "[WorkList]")
{
    Printer p = u1();
    for (const char* s : { "idle", "finished", "failed", "cancelled" }) {
        p.state = s;
        CHECK(can_confirm_plate(p));
    }
    for (const char* s : { "printing", "paused", "preparing", "" }) {
        p.state = s;
        CHECK_FALSE(can_confirm_plate(p));
    }
    p.state   = "idle";
    p.watched = false;
    CHECK_FALSE(can_confirm_plate(p));
}

TEST_CASE("work list: move before", "[WorkList]")
{
    std::vector<Job> jobs = { job("a"), job("b"), job("c") };
    auto order = [&] {
        std::string s;
        for (const Job& j : jobs) s += j.id;
        return s;
    };
    REQUIRE(move_before(jobs, "c", "a"));
    CHECK(order() == "cab");
    REQUIRE(move_before(jobs, "c", ""));
    CHECK(order() == "abc");
    REQUIRE(move_before(jobs, "a", "c"));
    CHECK(order() == "bac");
    CHECK_FALSE(move_before(jobs, "a", "a"));
    CHECK_FALSE(move_before(jobs, "zz", "a"));
    CHECK_FALSE(move_before(jobs, "a", "zz"));
    CHECK(order() == "bac");
}

TEST_CASE("work list: lanes and candidates", "[WorkList]")
{
    const Printer p1 = u1("sm:U1-0001");
    const Printer p2 = u1("sm:U1-0002");
    // Everything starts unless the table below says otherwise.
    std::map<std::string, Block> blocked;
    auto eval = [&](const Job& j) {
        auto it = blocked.find(j.id);
        return it == blocked.end() ? Decision::go() : Decision::no(it->second);
    };

    SECTION("a printer's own earlier job comes before a pool job; a pool job goes to the first eligible printer")
    {
        std::vector<Job> jobs = { pool_job("pool1"), job("own2", "sm:U1-0002"), job("own1", "sm:U1-0001") };
        CHECK(pick_candidate(jobs, p2, eval) == 0); // global order: the pool job is first
        std::swap(jobs[0], jobs[1]);              // own2, pool1, own1
        CHECK(pick_candidate(jobs, p2, eval) == 0);
        CHECK(pick_candidate(jobs, p1, eval) == 1);
    }
    SECTION("D10: filament, nozzle and not-before blocks may be passed")
    {
        std::vector<Job> jobs = { job("a"), job("b"), job("c") };
        blocked["a"]          = Block::FilamentMismatch;
        blocked["b"]          = Block::NotBefore;
        Block why             = Block::None;
        CHECK(pick_candidate(jobs, p1, eval, &why) == 2);
        CHECK(why == Block::FilamentMismatch);
    }
    SECTION("D10: never past a plate wait or a paused lane")
    {
        std::vector<Job> jobs = { job("a"), job("b") };
        for (Block b : { Block::PlateNotCleared, Block::LanePaused, Block::PrinterBusy, Block::ManualStart, Block::StatusUnknown }) {
            DYNAMIC_SECTION("blocked by " << block_name(b))
            {
                blocked["a"] = b;
                Block why    = Block::None;
                CHECK(pick_candidate(jobs, p1, eval, &why) == -1);
                CHECK(why == b);
            }
        }
    }
    SECTION("held jobs are skipped")
    {
        std::vector<Job> jobs = { job("a"), job("b") };
        jobs[0].hold          = true;
        CHECK(pick_candidate(jobs, p1, eval) == 1);
    }
    SECTION("a job of ours on the printer makes the lane busy")
    {
        std::vector<Job> jobs = { job("a"), job("b") };
        jobs[0].state           = State::Printing;
        jobs[0].attempt.printer = "sm:U1-0001";
        Block why               = Block::None;
        CHECK(pick_candidate(jobs, p1, eval, &why) == -1);
        CHECK(why == Block::PrinterBusy);
        CHECK(pick_candidate(jobs, p2, eval) == -1); // b is p1's: nothing for p2
    }
    SECTION("a pool job one printer cannot take is skipped there, not blocking")
    {
        std::vector<Job> jobs = { pool_job("pool1"), job("own1") };
        blocked["pool1"]      = Block::NozzleMismatch;
        CHECK(pick_candidate(jobs, p1, eval) == 1);
        std::vector<Job> other = { pool_job("pool2", "Snapmaker J1") };
        CHECK(pick_candidate(other, p1, eval) == -1);
    }
    SECTION("terminal and in-flight jobs elsewhere are not candidates")
    {
        std::vector<Job> jobs = { job("a"), job("b") };
        jobs[0].state         = State::Failed;
        CHECK(pick_candidate(jobs, p1, eval) == 1);
    }
}

TEST_CASE("work list: pool matching (D8)", "[WorkList]")
{
    CHECK(model_matches("Snapmaker U1", "snapmaker u1 "));
    CHECK_FALSE(model_matches("", ""));
    CHECK_FALSE(model_matches("Snapmaker U1", "Snapmaker J1"));
    CHECK(nozzles_match({ 0.4 }, {}));          // not reported: not checked (D9)
    CHECK(nozzles_match({ 0.4, 0.4 }, { 0.4, 0.4 }));
    CHECK_FALSE(nozzles_match({ 0.4, 0.4 }, { 0.4, 0.8 }));
    // PR 6: a one-nozzle file on a printer whose every nozzle is that diameter fits (a U1 reports
    // four toolheads); a file that does not say is "not checked" (it never starts by itself:
    // NozzleNotChecked), not a mismatch. worklist_compat_tests.cpp has the full table.
    CHECK(nozzles_match({ 0.4 }, { 0.4, 0.4 }));
    CHECK_FALSE(nozzles_match({ 0.6 }, { 0.4, 0.4 }));
    CHECK(nozzles_match({}, { 0.4 }));
    CHECK(nozzle_check({}, { 0.4 }) == Check::NotChecked);
    Job pj = pool_job("p");
    CHECK(lane_includes(pj, u1("sm:any")));
    Printer j1 = u1();
    j1.model   = "Snapmaker J1";
    CHECK_FALSE(lane_includes(pj, j1));
}

TEST_CASE("work list: quiet hours", "[WorkList]")
{
    CHECK_FALSE(in_quiet_hours({}, 0));
    CHECK_FALSE(in_quiet_hours({ 600, 600 }, 600));
    CHECK(in_quiet_hours({ 600, 700 }, 600));
    CHECK_FALSE(in_quiet_hours({ 600, 700 }, 700));
    CHECK(in_quiet_hours({ 22 * 60, 6 * 60 }, 23 * 60));
    CHECK(in_quiet_hours({ 22 * 60, 6 * 60 }, 60));
    CHECK_FALSE(in_quiet_hours({ 22 * 60, 6 * 60 }, 12 * 60));
}

TEST_CASE("work list: the document round-trips", "[WorkList]")
{
    Document d;
    d.rev    = 7;
    d.paused = false;
    Job a    = job("a");
    a.options = { { "timelapse", true } };
    a.mapping = json::array({ 2, 0 });
    a.payload_name = "a.gcode";
    a.payload_size = 1234;
    a.note         = "with brim";
    Job b          = pool_job("b");
    b.state        = State::Blocked;
    b.block_reason = Block::FilamentMismatch;
    d.jobs         = { a, b };
    d.rules["sm:U1-0001"].auto_start = true;
    d.tokens["sm:U1-0001"]            = make_token(u1(), "phone", NOW);
    d.settings.quiet                  = { 1320, 360 };
    d.settings.stagger_s              = 45;

    const ParseResult r = parse_document(document_to_json(d).dump());
    REQUIRE(r.ok);
    CHECK(r.dropped_jobs == 0);
    CHECK(r.doc.rev == 7);
    CHECK_FALSE(r.doc.paused);
    REQUIRE(r.doc.jobs.size() == 2);
    CHECK(r.doc.jobs[0].id == "a");
    CHECK(r.doc.jobs[0].target_printer == "sm:U1-0001");
    CHECK(r.doc.jobs[0].options["timelapse"] == true);
    CHECK(r.doc.jobs[0].mapping == json::array({ 2, 0 }));
    CHECK(r.doc.jobs[0].payload_size == 1234);
    CHECK(r.doc.jobs[0].auto_start);
    CHECK(r.doc.jobs[1].target_model == "Snapmaker U1");
    CHECK(r.doc.jobs[1].block_reason == Block::FilamentMismatch);
    CHECK(r.doc.rules.at("sm:U1-0001").auto_start);
    const PlateToken& t = r.doc.tokens.at("sm:U1-0001");
    CHECK(t.by == "phone");
    CHECK_FALSE(t.used);
    CHECK_FALSE(t.voided);
    CHECK(t.snapshot == snapshot_of(u1()));
    CHECK(r.doc.settings.quiet.start_min == 1320);
    CHECK(r.doc.settings.stagger_s == 45);

    // Display rows keep payload paths and the plate fingerprint behind.
    const json disp = job_display_json(a);
    CHECK_FALSE(disp["payload"].contains("name"));
    CHECK_FALSE(disp.contains("input_hash"));
    CHECK(disp["mapping"] == "fixed");
}

TEST_CASE("work list: garbage never throws and fails closed", "[WorkList]")
{
    for (const char* bad : { "", "{", "null", "[]", "42", "\"x\"", "{\"rev\":1}", "{\"jobs\":{}}" }) {
        ParseResult r;
        REQUIRE_NOTHROW(r = parse_document(bad));
        CHECK_FALSE(r.ok);
    }
    // A readable file with odd parts: bad jobs are dropped and counted, odd fields fall back.
    const std::string text = R"({"rev":"x","jobs":[
        {"id":"ok1","target":{"printer":"sm:A"},"state":"sending"},
        {"id":"ok1","target":{"printer":"sm:B"}},
        {"id":"../evil","target":{"printer":"sm:A"}},
        {"id":"nohost","target":{"printer":"host"}},
        {"id":"notarget"},
        {"id":"future","target":{"model":"X"},"state":"levitating","block_reason":"x","hold":"yes"},
        42],
      "plate_tokens":{"sm:A":{"printer_id":"sm:A","created":1}, "sm:B":{"printer_id":"sm:C"}},
      "rules":{"host":{"auto_start":true}},
      "settings":{"stagger_s":1}})";
    ParseResult r = parse_document(text);
    REQUIRE(r.ok);
    CHECK(r.doc.rev == 0);
    CHECK(r.doc.paused); // D22: a file that does not say is paused
    REQUIRE(r.doc.jobs.size() == 2);
    CHECK(r.dropped_jobs == 5);
    CHECK(r.doc.jobs[1].state == State::Unknown);
    CHECK_FALSE(r.doc.jobs[1].hold);
    // A token whose flags are missing reads as spent.
    REQUIRE(r.doc.tokens.count("sm:A") == 1);
    CHECK(r.doc.tokens.at("sm:A").used);
    CHECK(r.doc.tokens.count("sm:B") == 0);
    CHECK(r.doc.rules.empty());
    CHECK(r.doc.settings.stagger_s == DEFAULT_STAGGER_S);

    // A hub restart: a job found in Sending becomes Unknown.
    CHECK(r.doc.jobs[0].state == State::Sending);
    CHECK(recover_after_restart(r.doc) == 1);
    CHECK(r.doc.jobs[0].state == State::Unknown);
    CHECK(recover_after_restart(r.doc) == 0);
}

TEST_CASE("work list: revisions", "[WorkList]")
{
    CHECK(check_rev(5, json{ { "rev", 5 } }) == RevCheck::Ok);
    CHECK(check_rev(5, json{ { "rev", 4 } }) == RevCheck::Stale);
    CHECK(check_rev(5, json{ { "rev", 6 } }) == RevCheck::Stale);
    CHECK(check_rev(5, json::object()) == RevCheck::Missing);
    CHECK(check_rev(5, json{ { "rev", "5" } }) == RevCheck::Missing);
    CHECK(check_rev(5, json{ { "rev", 5.0 } }) == RevCheck::Missing);
    CHECK(check_rev(5, json::array()) == RevCheck::Missing);
}

TEST_CASE("work list: caps (D16)", "[WorkList]")
{
    Document d;
    CHECK(can_add(d, 1000) == CapCheck::Ok);
    CHECK(can_add(d, MAX_PAYLOAD_BYTES) == CapCheck::Ok);
    CHECK(can_add(d, MAX_PAYLOAD_BYTES + 1) == CapCheck::TooManyBytes);
    for (size_t i = 0; i < MAX_OPEN_JOBS; ++i) d.jobs.push_back(job("j" + std::to_string(i)));
    CHECK(open_jobs(d) == MAX_OPEN_JOBS);
    CHECK(can_add(d, 0) == CapCheck::TooManyJobs);
    // Done and handed-off jobs no longer count, nor hold bytes.
    d.jobs[0].state = State::Done;
    CHECK(can_add(d, 0) == CapCheck::Ok);
    Document e;
    Job big          = job("big");
    big.payload_size = MAX_PAYLOAD_BYTES - 10;
    e.jobs.push_back(big);
    CHECK(can_add(e, 10) == CapCheck::Ok);
    CHECK(can_add(e, 11) == CapCheck::TooManyBytes);
    e.jobs[0].state = State::Failed; // a failed job keeps its file
    CHECK(can_add(e, 11) == CapCheck::TooManyBytes);
    e.jobs[0].state = State::HandedOff;
    CHECK(can_add(e, 11) == CapCheck::Ok);
}

TEST_CASE("work list: history keeps 30 days and 500 rows (D15)", "[WorkList]")
{
    std::vector<HistoryRow> rows;
    for (int i = 0; i < 600; ++i) {
        HistoryRow h;
        h.job_id      = "h" + std::to_string(i);
        h.finished_at = NOW - i * 60;
        rows.push_back(h);
    }
    HistoryRow old;
    old.job_id      = "old";
    old.finished_at = NOW - HISTORY_MAX_AGE_S - 1;
    rows.push_back(old);
    prune_history(rows, NOW);
    REQUIRE(rows.size() == HISTORY_MAX_ROWS);
    CHECK(rows.front().job_id == "h0");
    CHECK(rows.back().job_id == "h499");

    const auto back = parse_history(history_to_json(rows).dump());
    CHECK(back.size() == rows.size());
    CHECK(parse_history("garbage").empty());

    Job j = job("x");
    j.state           = State::Done;
    j.attempt.printer = "sm:U1-0009";
    j.finished_at     = NOW;
    const HistoryRow h = history_row(j);
    CHECK(h.printer == "sm:U1-0009");
    CHECK(h.result == State::Done);
}
