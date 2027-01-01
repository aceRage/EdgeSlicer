#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/Utils/WorkListPhone.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::WorkList;
using json   = nlohmann::json;
namespace fs = boost::filesystem;

// Work List PR 9 (tests/design_work_list_queue.md, section 8; D13): the app's routes on the hub's
// token plane. What the phone may do, what only the PC may do (the auto-start switch, Resume lane,
// quiet hours, adding files, Hand off, It printed, settling a job in doubt), the body the store gets
// and the list the phone sees. Temp directories only; no hub, no printer, no network.

namespace {

constexpr Time NOW = 1800000000;
const char* const U1 = "sm:U1-PHONE";

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-phone-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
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

json u1_row(const std::string& id = U1, const std::string& status = "standby")
{
    return json{ { "id", id },          { "kind", "snapmaker" }, { "name", "U1 bench" }, { "model", "Snapmaker U1" }, { "online", true },
                 { "watched", true },   { "status", status },    { "status_at", NOW - 2 }, { "task", "last.gcode" },  { "stale", false },
                 { "ip", "192.0.2.10" } };
}

json add_body(long long rev, const std::string& file)
{
    return json{ { "rev", rev },
                 { "file", file },
                 { "job", { { "title", "Bracket" }, { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4 } } } },
                            { "target", { { "printer", U1 } } }, { "start", "manual" } } } };
}

bool has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

} // namespace

TEST_CASE("work list phone: the routes the app may use", "[WorkList][WorkListPhone]")
{
    struct Case { const char* method; const char* rest; Route::Kind kind; };
    for (const Case& c : { Case{ "GET", "", Route::Kind::List }, Case{ "GET", "/", Route::Kind::List },
                           Case{ "GET", "/history", Route::Kind::History }, Case{ "POST", "/jobs/abc", Route::Kind::Edit },
                           Case{ "POST", "/jobs/abc/move", Route::Kind::Move }, Case{ "POST", "/jobs/abc/remove", Route::Kind::Remove },
                           Case{ "POST", "/jobs/abc/requeue", Route::Kind::Requeue }, Case{ "POST", "/jobs/abc/start", Route::Kind::Start },
                           Case{ "POST", "/pause", Route::Kind::Pause },
                           Case{ "POST", "/printers/sm%3AU1-PHONE/plate_clear", Route::Kind::PlateClear } }) {
        INFO(c.method << " " << c.rest);
        const Phone::Gate g = Phone::route(c.method, c.rest);
        CHECK(g.status == 200);
        CHECK(g.route.kind == c.kind);
    }
    CHECK(Phone::route("POST", "/printers/sm%3AU1-PHONE/plate_clear").route.id == "sm%3AU1-PHONE");
    CHECK(Phone::route("POST", "/jobs/abc/start").route.id == "abc");
}

TEST_CASE("work list phone: the auto-start switch, Resume lane and quiet hours stay at the PC", "[WorkList][WorkListPhone]")
{
    // D13 and PR 7: the per-printer switch, the lane resume and the schedule answer 403 pc_only, in words.
    for (const char* rest : { "/printers/sm%3AU1-PHONE/rule", "/printers/sm%3AU1-PHONE/resume", "/settings" }) {
        INFO(rest);
        const Phone::Gate g = Phone::route("POST", rest);
        CHECK(g.status == 403);
        CHECK(g.code == "pc_only");
        CHECK(g.text.find("PC") != std::string::npos);
        CHECK(g.route.kind == Route::Kind::None); // nothing for the hub to act on
    }
    // Adding a file (it names a local path), Hand off and It printed: the PC's too.
    for (const char* rest : { "/jobs", "/jobs/abc/handoff", "/jobs/abc/printed" }) {
        INFO(rest);
        const Phone::Gate g = Phone::route("POST", rest);
        CHECK(g.status == 403);
        CHECK(g.code == "pc_only");
        CHECK(g.route.kind == Route::Kind::None);
    }
}

TEST_CASE("work list phone: the executor's routes do not exist on the token plane", "[WorkList][WorkListPhone]")
{
    for (const auto& mr : std::vector<std::pair<const char*, const char*>>{
             { "POST", "/tickets/redeem" }, { "POST", "/jobs/abc/outcome" }, { "GET", "/jobs/abc/payload" }, { "POST", "/jobs/abc/dispatch" },
             { "POST", "/rules" }, { "DELETE", "/jobs/abc" }, { "GET", "/jobs/abc/start" }, { "POST", "/jobs/../x/start" } }) {
        INFO(mr.first << " " << mr.second);
        const Phone::Gate g = Phone::route(mr.first, mr.second);
        CHECK(g.status == 404);
        CHECK(g.route.kind == Route::Kind::None);
    }
}

TEST_CASE("work list phone: an edit may only hold or release", "[WorkList][WorkListPhone]")
{
    json out;
    Reply r = Phone::body(Route::Kind::Edit, json{ { "rev", 4 }, { "hold", true } }, out);
    CHECK(r.status == 200);
    CHECK(out == json{ { "rev", 4 }, { "hold", true } });
    // The start rule (an automatic start), the target, not-before and the note are the PC's.
    for (const char* key : { "start", "target", "not_before", "note" }) {
        INFO(key);
        json in = { { "rev", 4 }, { "hold", false } };
        in[key] = key == std::string("start") ? json("auto") : json(1);
        r       = Phone::body(Route::Kind::Edit, in, out);
        CHECK(r.status == 403);
        CHECK(r.body.value("code", "") == "pc_only");
        CHECK(r.body.value("error", "").find(key) != std::string::npos);
    }
    r = Phone::body(Route::Kind::Edit, json{ { "rev", 4 } }, out);
    CHECK(r.status == 400);
    r = Phone::body(Route::Kind::Edit, json::array(), out);
    CHECK(r.status == 400);
}

TEST_CASE("work list phone: a Start body is the phone's, never a dry run", "[WorkList][WorkListPhone]")
{
    json       out;
    const json in = { { "rev", 7 },          { "confirm", true },          { "plate_clear", true }, { "printer", U1 },
                      { "mapping", "auto" }, { "ams_mapping", { 0, 1 } },  { "dry_run", true },     { "instance_pid", 4242 },
                      { "force", true },     { "by", "desktop" },          { "file", "C:/x.gcode" },
                      { "accept_warnings", { "nozzle_size:0=0.4/0.6" } } };
    const Reply r = Phone::body(Route::Kind::Start, in, out);
    CHECK(r.status == 200);
    CHECK(out.value("by", "") == "phone");
    CHECK_FALSE(out.contains("dry_run"));
    CHECK_FALSE(out.contains("instance_pid"));
    CHECK_FALSE(out.contains("force"));
    CHECK_FALSE(out.contains("accept_warnings"));
    CHECK_FALSE(out.contains("file"));
    CHECK(out.value("rev", 0) == 7);
    CHECK(out.value("confirm", false));
    CHECK(out.value("plate_clear", false));
    CHECK(out.value("printer", "") == U1);
    CHECK(out["ams_mapping"] == json({ 0, 1 }));

    // Move, remove, queue again, pause: only their own keys.
    Phone::body(Route::Kind::Move, json{ { "rev", 2 }, { "before", "j1" }, { "extra", 1 } }, out);
    CHECK(out == json{ { "rev", 2 }, { "before", "j1" } });
    Phone::body(Route::Kind::Remove, json{ { "rev", 2 }, { "force", true } }, out);
    CHECK(out == json{ { "rev", 2 } });
    Phone::body(Route::Kind::Requeue, json{ { "rev", 3 } }, out);
    CHECK(out == json{ { "rev", 3 } });
    Phone::body(Route::Kind::Pause, json{ { "paused", false }, { "rev", 9 } }, out);
    CHECK(out == json{ { "paused", false } });
    CHECK(Phone::body(Route::Kind::PlateClear, json{ { "by", "desktop" } }, out).status == 200);
    CHECK(out == json::object());
    // A kind the phone has no body for.
    CHECK(Phone::body(Route::Kind::Rule, json{ { "auto_start", true } }, out).status == 404);
}

TEST_CASE("work list phone: a job whose send is in doubt is settled at the PC", "[WorkList][WorkListPhone]")
{
    Job j;
    j.id    = "abc";
    j.state = State::Unknown;
    for (Route::Kind k : { Route::Kind::Remove, Route::Kind::Requeue }) {
        const Reply r = Phone::job_gate(k, &j);
        CHECK(r.status == 403);
        CHECK(r.body.value("code", "") == "pc_only");
    }
    j.state = State::Failed;
    CHECK(Phone::job_gate(Route::Kind::Requeue, &j).status == 200);
    CHECK(Phone::job_gate(Route::Kind::Remove, &j).status == 200);
    j.state = State::Queued;
    CHECK(Phone::job_gate(Route::Kind::Remove, &j).status == 200);
    CHECK(Phone::job_gate(Route::Kind::Remove, nullptr).status == 200); // the store answers no_job
}

TEST_CASE("work list phone: the list the app sees", "[WorkList][WorkListPhone]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    const std::string file = t.write("bracket.gcode", "; sliced\nG28\n");
    Reply             a    = s.add(add_body(0, file), u1_row(), "desktop", NOW);
    REQUIRE(a.status == 200);
    const json rows = json::array({ u1_row(), u1_row("sm:U1-BUSY", "printing"),
                                    json{ { "id", "host" }, { "kind", "host" }, { "name", "Preset host" } },
                                    json{ { "id", "sm:U1-OLD" }, { "kind", "snapmaker" }, { "model", "Snapmaker U1" }, { "online", true },
                                          { "watched", true }, { "status", "standby" }, { "status_at", NOW - 2 }, { "stale", true } } });
    REQUIRE(s.plate_clear(U1, u1_row(), "phone", NOW).status == 200);
    Reply l = s.list(NOW, rows);
    REQUIRE(l.status == 200);
    l.body["jobs"][0]["dry_run"] = { { "ok", true } }; // as the PC's tab may see it
    const json p = Phone::list(l.body, rows, NOW);

    CHECK(p.value("rev", 0) == l.body.value("rev", -1));
    REQUIRE(p["jobs"].size() == 1);
    CHECK_FALSE(p["jobs"][0].contains("dry_run"));
    CHECK_FALSE(p["jobs"][0]["payload"].contains("name")); // no file name inside files/
    CHECK_FALSE(p["jobs"][0].contains("input_hash"));
    // Nothing path-like, no address.
    const std::string dumped = p.dump();
    CHECK(dumped.find("192.0.2.10") == std::string::npos);
    CHECK(dumped.find(t.path.filename().string()) == std::string::npos);
    CHECK(dumped.find("bracket.gcode") == std::string::npos);

    // Printers: every target, never the preset's own host; the plate offered only on an idle, fresh row.
    std::map<std::string, json> by_id;
    for (const json& e : p["printers"]) by_id[e.value("id", "")] = e;
    CHECK(by_id.count("host") == 0);
    REQUIRE(by_id.count(U1) == 1);
    CHECK(by_id[U1].value("name", "") == "U1 bench");
    CHECK(by_id[U1].value("plate_offered", false));
    CHECK(by_id[U1].value("can_start", false));
    CHECK(by_id[U1]["plate_token"].value("active", false));
    CHECK(by_id[U1]["plate_token"].value("by", "") == "phone");
    CHECK_FALSE(by_id[U1].value("auto_start", true));
    CHECK_FALSE(by_id[U1].contains("ip"));
    REQUIRE(by_id.count("sm:U1-BUSY") == 1);
    CHECK_FALSE(by_id["sm:U1-BUSY"].value("plate_offered", true));
    CHECK(by_id["sm:U1-BUSY"]["plate_token"].is_null());
    REQUIRE(by_id.count("sm:U1-OLD") == 1);
    CHECK_FALSE(by_id["sm:U1-OLD"].value("plate_offered", true));

    // What the app may do, and what only the PC may.
    REQUIRE(p.contains("phone"));
    CHECK(p["phone"].value("api", 0) == Phone::API_VERSION);
    const auto actions = p["phone"]["actions"].get<std::vector<std::string>>();
    const auto pc      = p["phone"]["pc_only"].get<std::vector<std::string>>();
    for (const char* a : { "list", "hold", "move", "start", "plate_clear", "pause" }) CHECK(has(actions, a));
    for (const char* a : { "auto_start", "resume_lane", "settings" }) {
        CHECK(has(pc, a));
        CHECK_FALSE(has(actions, a));
    }
}

TEST_CASE("work list phone: the store refuses the PC's routes for a phone source", "[WorkList][WorkListPhone]")
{
    // Belt and braces under the route gate: the store itself refuses the switch, Resume lane and the
    // settings for anything but the PC's own tab.
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    const long long rev = s.snapshot().rev;
    CHECK(s.set_rule(U1, json{ { "rev", rev }, { "auto_start", true }, { "acknowledged", true } }, u1_row(), "phone", NOW).status != 200);
    CHECK(s.resume_lane(U1, json{ { "rev", rev } }, "phone").status != 200);
    CHECK(s.set_settings(json{ { "rev", rev }, { "stagger_s", 5 } }, "phone").status != 200);
    const auto rules = s.snapshot().rules;
    CHECK((rules.count(U1) == 0 || !rules.at(U1).auto_start));
}

TEST_CASE("work list phone: a phone Start is a real, manual start by the phone", "[WorkList][WorkListPhone]")
{
    TempDir t;
    Store   s(t.store());
    s.load(NOW);
    const std::string file = t.write("bracket.gcode", "; sliced\nG28\n");
    Reply             a    = s.add(add_body(0, file), u1_row(), "desktop", NOW);
    REQUIRE(a.status == 200);
    const std::string id = a.body.value("id", "");
    json              b;
    REQUIRE(Phone::body(Route::Kind::Start,
                        json{ { "rev", a.body.value("rev", 0) }, { "confirm", true }, { "plate_clear", true }, { "dry_run", true } }, b)
                .status == 200);
    const json  rows = json::array({ u1_row() });
    const Reply st   = s.start(id, b, u1_row(), true, NOW, rows);
    REQUIRE(st.status == 200);
    CHECK_FALSE(st.body.value("dry_run", true)); // the phone's dry_run was dropped
    const Document d = s.snapshot();
    REQUIRE(d.jobs.size() == 1);
    CHECK(d.jobs[0].state == State::Sending);
    CHECK(d.jobs[0].attempt.token_by == "phone");

    // The live check met a warning only the PC can accept: the job waits again, and the phone's list says why.
    const std::string why = "Not started: another nozzle. Press Start on the PC to see this warning and decide.";
    REQUIRE(s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW).status == 200);
    CHECK_FALSE(Phone::list(s.list(NOW, rows).body, rows, NOW)["jobs"][0].contains("auto_wait"));
    REQUIRE(s.outcome(id, json{ { "attempt", st.body["attempt"] }, { "result", "returned" }, { "error", why } }, NOW).status == 200);
    const json j = Phone::list(s.list(NOW, rows).body, rows, NOW)["jobs"][0];
    CHECK(j["state"] != "failed");
    CHECK(j["auto_wait"]["text"] == why);
}

TEST_CASE("work list phone: /pair lists work_list", "[WorkList][WorkListPhone][RemoteHub]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(has(f, Phone::FEATURE));
    CHECK(std::string(Phone::FEATURE) == "work_list");
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size()); // no flag twice
}
