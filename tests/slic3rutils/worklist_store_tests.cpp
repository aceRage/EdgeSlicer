#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <sstream>
#include <string>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// The hub's Work List store (design PR 2, section 6.2), on a temp directory: never the data dir.

namespace {

constexpr Time NOW = 1800000000;

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-test-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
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

std::string read(const fs::path& p)
{
    boost::nowide::ifstream f(p.string(), std::ios::binary);
    std::stringstream       ss;
    ss << f.rdbuf();
    return ss.str();
}

json u1_row(const std::string& id = "sm:U1-0001", const std::string& status = "standby")
{
    return json{ { "id", id },         { "kind", "snapmaker" }, { "model", "Snapmaker U1" }, { "online", true }, { "watched", true },
                 { "status", status }, { "status_at", NOW - 2 }, { "task", "last.gcode" },   { "stale", false } };
}

json add_body(long long rev, const std::string& file, const json& target = json{ { "printer", "sm:U1-0001" } })
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job", { { "title", "Bracket" }, { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4 } } } },
                            { "target", target }, { "start", "manual" } } } };
}

long long rev_of(const Store& s) { return s.snapshot().rev; }

} // namespace

TEST_CASE("work list store: routes", "[WorkList]")
{
    CHECK(parse_route("GET", "").kind == Route::Kind::List);
    CHECK(parse_route("GET", "/history").kind == Route::Kind::History);
    CHECK(parse_route("POST", "/jobs").kind == Route::Kind::Add);
    CHECK(parse_route("POST", "/pause").kind == Route::Kind::Pause);
    Route r = parse_route("POST", "/jobs/abc123");
    CHECK(r.kind == Route::Kind::Edit);
    CHECK(r.id == "abc123");
    CHECK(parse_route("POST", "/jobs/abc123/move").kind == Route::Kind::Move);
    CHECK(parse_route("POST", "/jobs/abc123/remove").kind == Route::Kind::Remove);
    r = parse_route("POST", "/printers/sm%3AU1-0001/plate_clear");
    CHECK(r.kind == Route::Kind::PlateClear);
    CHECK(r.id == "sm%3AU1-0001");
    // PR 5: start, outcome, hand off, requeue, printed, the ticket and the payload.
    CHECK(parse_route("POST", "/jobs/abc/start").kind == Route::Kind::Start);
    CHECK(parse_route("POST", "/jobs/abc/outcome").kind == Route::Kind::Outcome);
    CHECK(parse_route("POST", "/jobs/abc/handoff").kind == Route::Kind::HandOff);
    CHECK(parse_route("POST", "/jobs/abc/requeue").kind == Route::Kind::Requeue);
    CHECK(parse_route("POST", "/jobs/abc/printed").kind == Route::Kind::Printed);
    CHECK(parse_route("POST", "/tickets/redeem").kind == Route::Kind::Redeem);
    CHECK(parse_route("GET", "/jobs/abc/payload").kind == Route::Kind::Payload);
    CHECK(parse_route("POST", "/jobs/abc/payload").kind == Route::Kind::None);
    CHECK(parse_route("GET", "/jobs/abc/start").kind == Route::Kind::None);
    // There is no dispatch route; the PR 7 rule route is per printer (/printers/<id>/rule), never /rules.
    for (const char* bad : { "/jobs/abc/dispatch", "/rules", "/jobs/../x", "/jobs/a b", "/printers//plate_clear",
                             "/printers/a/b/plate_clear", "/jobs/abc/move/x", "/nothing" })
        CHECK(parse_route("POST", bad).kind == Route::Kind::None);
    CHECK(parse_route("GET", "/jobs").kind == Route::Kind::None);
    CHECK(parse_route("DELETE", "").kind == Route::Kind::None);
}

TEST_CASE("work list store: a new store is empty and paused (D22)", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    const Reply r = s.list(NOW);
    CHECK(r.status == 200);
    CHECK(r.body["paused"] == true);
    CHECK(r.body["rev"] == 0);
    CHECK(r.body["jobs"].empty());
    CHECK_FALSE(r.body.contains("notice"));
}

TEST_CASE("work list store: add, edit, move, remove with revisions", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket plate 1.gcode", "G28\nG1 X10\n");
    Store             s(t.store());
    s.load(NOW);

    // Every edit names a revision.
    json no_rev = add_body(0, file);
    no_rev.erase("rev");
    CHECK(s.add(no_rev, u1_row(), "desktop", NOW).status == 400);

    Reply a = s.add(add_body(0, file), u1_row(), "desktop", NOW);
    REQUIRE(a.status == 200);
    const std::string id1 = a.body["id"];
    CHECK(a.body["rev"] == 1);
    CHECK(a.body["job"]["state"] == "queued");
    CHECK_FALSE(a.body["job"]["payload"].contains("name")); // no payload path leaves the store
    const std::string payload = s.payload_path(id1);
    REQUIRE_FALSE(payload.empty());
    CHECK(read(payload) == "G28\nG1 X10\n");
    CHECK(fs::path(payload).filename().string() == "Bracket_plate_1.gcode");
    CHECK(s.snapshot().jobs[0].payload_sha256.size() == 64);
    CHECK(s.snapshot().jobs[0].created == NOW);

    // The same rev again is stale: the list moved on. The 409 carries the current list.
    Reply stale = s.add(add_body(0, file), u1_row(), "desktop", NOW);
    CHECK(stale.status == 409);
    CHECK(stale.body["code"] == "stale");
    CHECK(stale.body["rev"] == 1);
    CHECK(stale.body["list"]["jobs"].size() == 1);

    Reply b = s.add(add_body(1, file), u1_row(), "desktop", NOW);
    REQUIRE(b.status == 200);
    const std::string id2 = b.body["id"];
    CHECK(id2 != id1);

    // Move "2 before 1".
    CHECK(s.move(id2, json{ { "rev", 1 }, { "before", id1 } }).status == 409);
    REQUIRE(s.move(id2, json{ { "rev", 2 }, { "before", id1 } }).status == 200);
    CHECK(s.snapshot().jobs[0].id == id2);
    CHECK(s.move("nosuch", json{ { "rev", 3 }, { "before", "" } }).status == 404);

    // Edit.
    Reply e = s.edit(id1, json{ { "rev", 3 }, { "hold", true }, { "note", "use the textured plate" }, { "not_before", NOW + 3600 } },
                     json(), NOW);
    REQUIRE(e.status == 200);
    CHECK(e.body["job"]["hold"] == true);
    CHECK(e.body["job"]["note"] == "use the textured plate");
    CHECK(s.edit(id1, json{ { "rev", 4 }, { "hold", "yes" } }, json(), NOW).status == 400);
    CHECK(s.edit(id1, json{ { "rev", 4 }, { "start", "sometimes" } }, json(), NOW).status == 400);
    // Retarget to a pool of the right model, then to one of the wrong model.
    CHECK(s.edit(id1, json{ { "rev", 4 }, { "target", { { "model", "Snapmaker U1" } } } }, json(), NOW).status == 200);
    Reply wrong = s.edit(id1, json{ { "rev", 5 }, { "target", { { "model", "Snapmaker J1" } } } }, json(), NOW);
    CHECK(wrong.status == 409);
    CHECK(wrong.body["code"] == "model_mismatch");
    CHECK(s.edit(id1, json{ { "rev", 5 }, { "target", { { "printer", "host" } } } }, json(), NOW).status == 400);

    // Remove: the payload goes with the job.
    REQUIRE(s.remove(id1, json{ { "rev", 5 } }, NOW).status == 200);
    CHECK_FALSE(fs::exists(fs::path(payload).parent_path()));
    CHECK(s.snapshot().jobs.size() == 1);
    CHECK(s.remove(id1, json{ { "rev", 6 } }, NOW).status == 404);

    // Everything survives a reload (a hub restart).
    Store again(t.store());
    again.load(NOW + 10);
    CHECK(again.snapshot().rev == 6);
    REQUIRE(again.snapshot().jobs.size() == 1);
    CHECK(again.snapshot().jobs[0].id == id2);
}

TEST_CASE("work list store: what an add refuses", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    const std::string gcode = t.write("part.gcode", "G28\n");

    CHECK(s.add(add_body(0, (t.path / "missing.gcode").string()), u1_row(), "desktop", NOW).body["code"] == "no_file");
    CHECK(s.add(add_body(0, t.write("model.stl", "solid")), u1_row(), "desktop", NOW).body["code"] == "not_sliced");
    CHECK(s.add(add_body(0, t.write("empty.gcode", "")), u1_row(), "desktop", NOW).body["code"] == "no_file");
    // A printer the hub does not know, and a printer of another model (D8).
    CHECK(s.add(add_body(0, gcode), json(), "desktop", NOW).body["code"] == "unknown_printer");
    json j1 = u1_row();
    j1["model"] = "Snapmaker J1";
    CHECK(s.add(add_body(0, gcode), j1, "desktop", NOW).body["code"] == "model_mismatch");
    // Not a target: the preset's own host and the Device tab's connect (D21).
    CHECK(s.add(add_body(0, gcode, json{ { "printer", "connect" } }), json(), "desktop", NOW).body["code"] == "bad_target");
    // A pool of another model than the file.
    CHECK(s.add(add_body(0, gcode, json{ { "model", "Snapmaker J1" } }), json(), "desktop", NOW).body["code"] == "model_mismatch");
    CHECK(s.add(add_body(0, t.write("p.gcode.3mf", "PK")), u1_row(), "desktop", NOW).status == 200);
    CHECK(s.snapshot().jobs.size() == 1);
    CHECK(s.snapshot().rev == 1);
}

TEST_CASE("work list store: a file whose model is unknown goes to one printer and stays manual", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    json body = add_body(0, t.write("x.gcode", "G28\n"));
    body["job"]["sliced_for"]["printer_model"] = "";
    body["job"]["start"]                       = "auto";
    Reply r = s.add(body, u1_row(), "desktop", NOW);
    REQUIRE(r.status == 200);
    CHECK(r.body["job"]["start"] == "manual");
    CHECK(s.edit(r.body["id"], json{ { "rev", 1 }, { "start", "auto" } }, json(), NOW).body["code"] == "model_unknown");
    json pool = add_body(1, t.write("y.gcode", "G28\n"), json{ { "model", "Snapmaker U1" } });
    pool["job"]["sliced_for"]["printer_model"] = "";
    CHECK(s.add(pool, json(), "desktop", NOW).body["code"] == "model_unknown");
}

TEST_CASE("work list store: pause and resume are always allowed", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    CHECK(s.set_paused(json{ { "paused", "no" } }).status == 400);
    Reply r = s.set_paused(json{ { "paused", false } });
    CHECK(r.status == 200);
    CHECK(r.body["paused"] == false);
    CHECK(r.body["rev"] == 1);
    CHECK(s.set_paused(json{ { "paused", false } }).body["rev"] == 1); // no change, no new rev
    CHECK(s.set_paused(json{ { "paused", true } }).body["rev"] == 2);
}

TEST_CASE("work list store: plate clear", "[WorkList]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    CHECK(s.plate_clear("sm:U1-0001", json(), "desktop", NOW).body["code"] == "unknown_printer");
    CHECK(s.plate_clear("connect", u1_row("connect"), "desktop", NOW).body["code"] == "not_a_target");
    CHECK(s.plate_clear("sm:U1-0001", u1_row("sm:U1-0001", "printing"), "desktop", NOW).body["code"] == "plate_not_offered");
    json unwatched     = u1_row();
    unwatched["watched"] = false;
    CHECK(s.plate_clear("sm:U1-0001", unwatched, "desktop", NOW).body["code"] == "plate_not_offered");
    json stale     = u1_row();
    stale["stale"] = true;
    CHECK(s.plate_clear("sm:U1-0001", stale, "desktop", NOW).body["code"] == "status_unknown");
    CHECK(s.snapshot().tokens.empty());

    Reply r = s.plate_clear("sm:U1-0001", u1_row(), "desktop", NOW);
    REQUIRE(r.status == 200);
    const PlateToken tok = s.snapshot().tokens.at("sm:U1-0001");
    CHECK(tok.created == NOW);
    CHECK_FALSE(tok.used);
    CHECK(tok.snapshot.state == "idle");
    CHECK(tok.snapshot.job == "last.gcode");
    const Reply l = s.list(NOW + 60);
    CHECK(l.body["plate_tokens"]["sm:U1-0001"]["active"] == true);
    CHECK(l.body["plate_tokens"]["sm:U1-0001"]["age_s"] == 60);
    CHECK(s.list(NOW + TOKEN_MAX_AGE_S + 1).body["plate_tokens"]["sm:U1-0001"]["active"] == false);
}

TEST_CASE("work list store: a hub restart turns Sending into Unknown, and garbage is set aside", "[WorkList]")
{
    TempDir         t;
    const fs::path  dir = t.path / "worklist";
    fs::create_directories(dir);

    SECTION("Sending -> Unknown, written back with a notice")
    {
        const json doc = { { "version", 1 },
                           { "rev", 4 },
                           { "paused", false },
                           { "jobs",
                             { { { "id", "j1" }, { "target", { { "printer", "sm:U1-0001" } } }, { "state", "sending" } },
                               { { "id", "j2" }, { "target", { { "printer", "sm:U1-0001" } } }, { "state", "queued" } } } } };
        t.write("worklist/worklist.json", doc.dump());
        Store s(dir.string());
        s.load(NOW);
        const Document d = s.snapshot();
        REQUIRE(d.jobs.size() == 2);
        CHECK(d.jobs[0].state == State::Unknown);
        CHECK(d.jobs[1].state == State::Queued);
        CHECK(d.rev == 5);
        CHECK_FALSE(s.notice().empty());
        const ParseResult again = parse_document(read(dir / "worklist.json"));
        REQUIRE(again.ok);
        CHECK(again.doc.jobs[0].state == State::Unknown);
        // An Unknown job is removed only by a person (and leaves a History row).
        CHECK(s.remove("j1", json{ { "rev", 5 } }, NOW).status == 200);
        CHECK(s.history().body["rows"].size() == 1);
        CHECK(s.history().body["rows"][0]["result"] == "unknown");
    }
    SECTION("garbage")
    {
        t.write("worklist/worklist.json", "{ this is not json");
        Store s(dir.string());
        REQUIRE_NOTHROW(s.load(NOW));
        CHECK(s.snapshot().jobs.empty());
        CHECK(s.snapshot().paused);
        CHECK(fs::exists(dir / ("worklist.json.broken-" + std::to_string(NOW))));
        CHECK_FALSE(s.notice().empty());
        CHECK(s.list(NOW).body.contains("notice"));
    }
    SECTION("a job on its way cannot be removed")
    {
        const json doc = { { "rev", 1 },
                           { "jobs", { { { "id", "p1" }, { "target", { { "printer", "sm:U1-0001" } } }, { "state", "printing" } } } } };
        t.write("worklist/worklist.json", doc.dump());
        Store s(dir.string());
        s.load(NOW);
        CHECK(s.remove("p1", json{ { "rev", 1 } }, NOW).body["code"] == "busy");
        CHECK(s.edit("p1", json{ { "rev", 1 }, { "hold", true } }, json(), NOW).body["code"] == "not_editable");
    }
}

TEST_CASE("work list store: the open-jobs cap refuses an add (D16)", "[WorkList]")
{
    TempDir t;
    const fs::path dir = t.path / "worklist";
    fs::create_directories(dir);
    json jobs = json::array();
    for (size_t i = 0; i < MAX_OPEN_JOBS; ++i)
        jobs.push_back({ { "id", "j" + std::to_string(i) }, { "target", { { "printer", "sm:U1-0001" } } }, { "state", "queued" } });
    t.write("worklist/worklist.json", json{ { "rev", 9 }, { "jobs", jobs } }.dump());
    Store s(dir.string());
    s.load(NOW);
    const Reply r = s.add(add_body(9, t.write("a.gcode", "G28\n")), u1_row(), "desktop", NOW);
    CHECK(r.status == 409);
    CHECK(r.body["code"] == "too_many_jobs");
    CHECK(s.snapshot().jobs.size() == MAX_OPEN_JOBS);
    CHECK_FALSE(fs::exists(dir / "files" / "j0"));
}

TEST_CASE("work list store: history keeps its limits across a reload (D15)", "[WorkList]")
{
    TempDir t;
    const fs::path dir = t.path / "worklist";
    fs::create_directories(dir);
    std::vector<HistoryRow> rows;
    HistoryRow keep, old;
    keep.job_id      = "keep";
    keep.finished_at = NOW - 60;
    old.job_id       = "old";
    old.finished_at  = NOW - HISTORY_MAX_AGE_S - 10;
    rows             = { keep, old };
    t.write("worklist/history.json", history_to_json(rows).dump());
    Store s(dir.string());
    s.load(NOW);
    const json h = s.history().body;
    REQUIRE(h["rows"].size() == 1);
    CHECK(h["rows"][0]["job_id"] == "keep");
    CHECK(parse_history(read(dir / "history.json")).size() == 1);
}

TEST_CASE("work list store: sha256 of a file", "[WorkList]")
{
    TempDir t;
    CHECK(Store::sha256_file(t.write("abc.txt", "abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(Store::sha256_file((t.path / "none").string()).empty());
}

// ---- PR 5: manual Start, the dispatch ticket, following the printer ------------------------------------

namespace {

json u1_follow_row(const std::string& status, const std::string& task, Time at)
{
    json r         = u1_row();
    r["status"]    = status;
    r["task"]      = task;
    r["status_at"] = at;
    return r;
}

json start_body(long long rev)
{
    return json{ { "rev", rev }, { "confirm", true }, { "plate_clear", true } };
}

} // namespace

TEST_CASE("work list store: a manual start needs the confirm sheet and a ready printer", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];
    const long long   rev = rev_of(s);

    json no_confirm = start_body(rev);
    no_confirm.erase("confirm");
    CHECK(s.start(id, no_confirm, u1_row(), true, NOW).body["code"] == "confirm_required");
    json no_plate = start_body(rev);
    no_plate["plate_clear"] = false;
    CHECK(s.start(id, no_plate, u1_row(), true, NOW).body["code"] == "plate_not_confirmed");
    CHECK(s.start(id, start_body(rev - 1), u1_row(), true, NOW).body["code"] == "stale");
    CHECK(s.start(id, start_body(rev), u1_row("sm:U1-0001", "printing"), true, NOW).body["code"] == "printer_busy");
    CHECK(s.start(id, start_body(rev), json(), true, NOW).body["code"] == "unknown_printer");
    json stale_row     = u1_row();
    stale_row["stale"] = true;
    CHECK(s.start(id, start_body(rev), stale_row, true, NOW).body["code"] == "status_unknown");
    CHECK(s.start(id, start_body(rev), u1_row(), false, NOW).body["code"] == "needs_slicer");
    json other         = start_body(rev);
    other["printer"]   = "sm:U1-0002";
    CHECK(s.start(id, other, u1_row(), true, NOW).body["code"] == "wrong_printer");
    // Nothing changed so far.
    CHECK(rev_of(s) == rev);
    CHECK(s.snapshot().jobs[0].state == State::Queued);
    CHECK_FALSE(s.dispatch_running(NOW));
}

TEST_CASE("work list store: Bambu without a LAN route is never started (manual only)", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Box.gcode.3mf", "PK");
    Store             s(t.store());
    s.load(NOW);
    json bambu = { { "id", "01P00A000000001" }, { "kind", "bambu" }, { "model", "Bambu Lab P1S" }, { "online", true },
                   { "watched", true }, { "print_status", "IDLE" }, { "status_at", NOW - 2 }, { "lan_mode", false }, { "stale", false } };
    json body  = add_body(0, file, json{ { "printer", "01P00A000000001" } });
    body["job"]["sliced_for"]["printer_model"] = "Bambu Lab P1S";
    const Reply a = s.add(body, bambu, "desktop", NOW);
    REQUIRE(a.status == 200);
    const Reply r = s.start(a.body["id"], start_body(rev_of(s)), bambu, true, NOW);
    CHECK(r.status == 409);
    CHECK(r.body["code"] == "manual_only");
    // Hand off is the way: the job goes to History and its file is dropped.
    const std::string path = s.payload_path(a.body["id"]);
    REQUIRE(s.payload(a.body["id"]).status == 200);
    CHECK(s.hand_off(a.body["id"], json{ { "rev", rev_of(s) } }, NOW).status == 200);
    CHECK(s.snapshot().jobs.empty());
    CHECK_FALSE(fs::exists(path));
    const Reply h = s.history();
    REQUIRE(h.body["rows"].size() == 1);
    CHECK(h.body["rows"][0]["result"] == "handed_off");
}

TEST_CASE("work list store: start, redeem once, sent, follow the printer to Done", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];
    json body            = start_body(rev_of(s));
    body["mapping"]      = "0:1";
    const Reply st       = s.start(id, body, u1_row(), true, NOW);
    REQUIRE(st.status == 200);
    const std::string ticket = st.body["ticket"], attempt = st.body["attempt"];
    CHECK(ticket.size() == 32);
    CHECK(s.snapshot().jobs[0].state == State::Sending);
    CHECK(s.snapshot().jobs[0].attempt.printer == "sm:U1-0001");
    CHECK(s.snapshot().tokens.at("sm:U1-0001").used); // the click's token is spent
    CHECK(s.dispatch_running(NOW));
    // One dispatch at a time.
    const std::string id2 = s.add(add_body(rev_of(s), file), u1_row(), "desktop", NOW).body["id"];
    CHECK(s.start(id2, start_body(rev_of(s)), u1_row(), true, NOW).body["code"] == "dispatch_busy");

    // The ticket is single use.
    CHECK(s.redeem(json{ { "ticket", "nope" } }, NOW).status == 400);
    const Reply rd = s.redeem(json{ { "ticket", ticket } }, NOW + 1);
    REQUIRE(rd.status == 200);
    CHECK(rd.body["overrides"]["mapping"] == "0:1");
    CHECK(rd.body["dry_run"] == false);
    CHECK(read(rd.body["payload_path"].get<std::string>()) == "G28\n");
    CHECK(s.redeem(json{ { "ticket", ticket } }, NOW + 1).status == 410);

    // A wrong attempt is refused; the right one moves it to Printing.
    CHECK(s.outcome(id, json{ { "attempt", "x" }, { "result", "sent" } }, NOW + 5).status == 409);
    REQUIRE(s.outcome(id, json{ { "attempt", attempt }, { "result", "sent" }, { "archive_id", "20261218-1" } }, NOW + 5).status == 200);
    CHECK(s.snapshot().jobs[0].state == State::Printing);
    CHECK(s.snapshot().jobs[0].attempt.archive_id == "20261218-1");
    CHECK_FALSE(s.dispatch_running(NOW + 5));

    // The printer still shows the previous print finished: that is not ours.
    CHECK(s.observe_printers(json::array({ u1_follow_row("complete", "last.gcode", NOW + 10) }), NOW + 10) == 0);
    CHECK(s.snapshot().jobs[0].state == State::Printing);
    // Printing our file latches; then complete -> Done, History, payload dropped.
    CHECK(s.observe_printers(json::array({ u1_follow_row("printing", "Bracket.gcode", NOW + 20) }), NOW + 20) == 1);
    CHECK(s.snapshot().jobs[0].attempt.seen_printing);
    const std::string path = s.payload_path(id);
    CHECK(s.observe_printers(json::array({ u1_follow_row("complete", "Bracket.gcode", NOW + 30) }), NOW + 30) == 1);
    REQUIRE(s.snapshot().jobs.size() == 1); // only the second job is left
    CHECK(s.snapshot().jobs[0].id == id2);
    CHECK_FALSE(fs::exists(path));
    const Reply h = s.history();
    REQUIRE(h.body["rows"].size() == 1);
    CHECK(h.body["rows"][0]["result"] == "done");
    CHECK(h.body["rows"][0]["archive_id"] == "20261218-1");
}

TEST_CASE("work list store: failed and lost sends, requeue and It printed", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];

    // Refused before anything left the PC -> Failed, keeps its file, can be queued again.
    Reply st = s.start(id, start_body(rev_of(s)), u1_row(), true, NOW);
    REQUIRE(st.status == 200);
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
    REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "failed" }, { "error", "refused" } }, NOW + 1).status == 200);
    CHECK(s.snapshot().jobs[0].state == State::Failed);
    CHECK(s.snapshot().jobs[0].attempt.error == "refused");
    CHECK_FALSE(s.payload_path(id).empty());
    CHECK(s.printed(id, json{ { "rev", rev_of(s) } }, NOW).status == 409); // only Unknown
    REQUIRE(s.requeue(id, json{ { "rev", rev_of(s) } }).status == 200);
    CHECK(s.snapshot().jobs[0].state == State::Queued);

    // Went wrong after the upload began -> Unknown; "It printed" -> History.
    st = s.start(id, start_body(rev_of(s)), u1_row(), true, NOW + 2);
    REQUIRE(st.status == 200);
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW + 2).status == 200);
    REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "lost" } }, NOW + 3).status == 200);
    CHECK(s.snapshot().jobs[0].state == State::Unknown);
    CHECK(s.requeue(id, json{ { "rev", rev_of(s) - 1 } }).status == 409); // stale
    REQUIRE(s.printed(id, json{ { "rev", rev_of(s) } }, NOW + 4).status == 200);
    CHECK(s.snapshot().jobs.empty());
    CHECK(s.history().body["rows"][0]["result"] == "done");
}

TEST_CASE("work list store: a printer failing or cancelling the print keeps the job", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];
    const Reply       st = s.start(id, start_body(rev_of(s)), u1_row(), true, NOW);
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
    REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "sent" } }, NOW + 1).status == 200);
    s.observe_printers(json::array({ u1_follow_row("printing", "bracket", NOW + 10) }), NOW + 10);
    // A stale row says nothing.
    json old = u1_follow_row("cancelled", "Bracket.gcode", NOW + 20);
    old["stale"] = true;
    CHECK(s.observe_printers(json::array({ old }), NOW + 20) == 0);
    CHECK(s.observe_printers(json::array({ u1_follow_row("cancelled", "Bracket.gcode", NOW + 30) }), NOW + 30) == 1);
    CHECK(s.snapshot().jobs[0].state == State::Cancelled);
    CHECK_FALSE(s.payload_path(id).empty());
}

TEST_CASE("work list store: tickets expire and silent executors end in Unknown", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];

    // Never redeemed: Failed (nothing left the PC).
    Reply st = s.start(id, start_body(rev_of(s)), u1_row(), true, NOW);
    REQUIRE(st.status == 200);
    CHECK(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW + Store::TICKET_TTL_S + 1).status == 410);
    CHECK(s.observe_printers(json::array(), NOW + Store::TICKET_TTL_S + 1) == 1);
    CHECK(s.snapshot().jobs[0].state == State::Failed);
    REQUIRE(s.requeue(id, json{ { "rev", rev_of(s) } }).status == 200);

    // Redeemed, then silence past the send deadline: Unknown.
    st = s.start(id, start_body(rev_of(s)), u1_follow_row("standby", "last.gcode", NOW + 98), true, NOW + 100);
    REQUIRE(st.status == 200);
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW + 100).status == 200);
    CHECK(s.observe_printers(json::array(), NOW + 200) == 0);
    CHECK(s.observe_printers(json::array(), NOW + 101 + SEND_DEADLINE_S) == 1);
    CHECK(s.snapshot().jobs[0].state == State::Unknown);
    // PR 8: a person's send in doubt pauses the lane; a person resumes it after looking.
    CHECK(s.snapshot().rules.at("sm:U1-0001").lane_paused);
    REQUIRE(s.resume_lane("sm:U1-0001", json{ { "rev", rev_of(s) } }, "desktop").status == 200);

    // An undelivered dispatch fails at once.
    REQUIRE(s.requeue(id, json{ { "rev", rev_of(s) } }).status == 200);
    const Time later = NOW + 5000;
    st = s.start(id, start_body(rev_of(s)), u1_follow_row("standby", "last.gcode", later - 2), true, later);
    REQUIRE(st.status == 200);
    s.dispatch_undelivered(st.body["ticket"], "no window", later);
    CHECK(s.snapshot().jobs[0].state == State::Failed);
    CHECK_FALSE(s.dispatch_running(later));
}

TEST_CASE("work list store: a dry run changes nothing in the list", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const std::string id  = s.add(add_body(0, file), u1_row(), "desktop", NOW).body["id"];
    const long long   rev = rev_of(s);
    json body             = start_body(rev);
    body["dry_run"]       = true;
    const Reply st        = s.start(id, body, u1_row(), true, NOW);
    REQUIRE(st.status == 200);
    CHECK(st.body["dry_run"] == true);
    CHECK(rev_of(s) == rev);
    CHECK(s.snapshot().jobs[0].state == State::Queued);
    CHECK(s.snapshot().tokens.count("sm:U1-0001") == 0);
    const Reply rd = s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW);
    REQUIRE(rd.status == 200);
    CHECK(rd.body["dry_run"] == true);
    REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "dry_run" } }, NOW + 1).status == 200);
    const Reply l = s.list(NOW + 1);
    CHECK(l.body["jobs"][0]["state"] == "queued");
    CHECK(l.body["jobs"][0]["dry_run"]["ok"] == true);
    CHECK(l.body["dispatch_running"] == false);
}

TEST_CASE("work list store: a pool job starts on the picked printer of its model", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    Store             s(t.store());
    s.load(NOW);
    const Reply a = s.add(add_body(0, file, json{ { "model", "Snapmaker U1" } }), json(), "desktop", NOW);
    REQUIRE(a.status == 200);
    const std::string id = a.body["id"];
    CHECK(s.start(id, start_body(rev_of(s)), u1_row(), true, NOW).body["code"] == "printer_required");
    json body       = start_body(rev_of(s));
    body["printer"] = "sm:U1-0001";
    const Reply st  = s.start(id, body, u1_row(), true, NOW);
    REQUIRE(st.status == 200);
    CHECK(s.snapshot().jobs[0].attempt.printer == "sm:U1-0001");
    CHECK(s.snapshot().jobs[0].target_printer.empty()); // still a pool job
}
