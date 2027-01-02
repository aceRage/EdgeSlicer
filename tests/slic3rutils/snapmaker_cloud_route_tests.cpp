#include <catch2/catch.hpp>

#include "slic3r/GUI/SnapmakerCloudRoute.hpp"
#include "slic3r/Utils/WorkListAuto.hpp"
#include "slic3r/Utils/WorkListCompat.hpp"
#include "slic3r/Utils/WorkListDispatcher.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

// Work List PR 12: a U1 reached through the Device tab's Snapmaker cloud session. Everything here runs on
// a fake session and a fake storage: no cloud, no account, no printer.

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace Route = Slic3r::GUI::SnapmakerCloudRoute;
namespace WL    = Slic3r::WorkList;
namespace fs    = boost::filesystem;
using json      = nlohmann::json;

namespace {

constexpr WL::Time NOW = 1800000000;
const std::string  SN  = "U1-0001";

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("cloud-route-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string store() const { return (path / "worklist").string(); }
    std::string write(const std::string& name, const std::string& data) const
    {
        const fs::path          p = path / name;
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << data;
        return p.string();
    }
};

json printer_status(const std::string& state, const std::string& file = "")
{
    return json{ { "print_stats", { { "state", state }, { "filename", file }, { "message", "" } } },
                 { "extruder", { { "nozzle_diameter", 0.4 }, { "temperature", 25.0 }, { "target", 0.0 } } },
                 { "print_task_config",
                   { { "filament_type", { "PLA", "PETG" } }, { "filament_color_rgba", { "FF0000FF", "000000FF" } }, { "filament_exist", { true, true } } } } };
}

struct FakeSession : Route::Session
{
    std::string                                           sn { SN };
    std::string                                           state { "standby" };
    std::string                                           after_start { "printing" };
    std::vector<std::pair<std::string, json>>             calls;
    std::function<void(const std::string&, const json&)>  listener;
    std::string                                           switch_on;      // another printer from this method on
    std::map<std::string, Route::Sent>                    silent;         // method -> no answer
    std::map<std::string, json>                           answers;        // method -> reply
    json                                                  pull_news = json::array({ { { "state", "ready" }, { "path", "gcodes/Bracket.gcode" } } });
    std::string                                           news_from { SN };
    long long                                             size { 4 };

    std::string serial() override { return sn; }
    void        watch_pull(std::function<void(const std::string&, const json&)> f) override { listener = std::move(f); }
    Route::Sent request(const std::string& serial, const std::string& method, const json& params, int, json& reply) override
    {
        if (method == switch_on) sn = "U1-0002";
        if (serial != sn) return Route::Sent::Refused;
        calls.emplace_back(method, params);
        if (silent.count(method)) return Route::Sent::NoAnswer;
        if (answers.count(method)) {
            reply = answers[method];
            return Route::Sent::Answered;
        }
        if (method == "printer.objects.query") reply = { { "data", { { "status", printer_status(state, state == "standby" ? "" : "Bracket.gcode") } } } };
        else if (method == "server.files.metadata") reply = { { "data", { { "size", size } } } };
        else reply = { { "data", "ok" } };
        if (method == "server.files.pull" && listener)
            for (const json& n : pull_news) listener(news_from, json::array({ n }));
        if (method == "printer.print.start") state = after_start;
        return Route::Sent::Answered;
    }
    int count(const std::string& method) const
    {
        return (int) std::count_if(calls.begin(), calls.end(), [&](const auto& c) { return c.first == method; });
    }
    json params_of(const std::string& method) const
    {
        for (const auto& c : calls)
            if (c.first == method) return c.second;
        return json();
    }
};

struct FakeStorage : Route::Storage
{
    int                   puts { 0 };
    bool                  works { true };
    std::function<void()> during;
    bool put(const std::string&, const std::string&, const std::string& serial, std::function<void(int)>, std::string& url, std::string& error) override
    {
        ++puts;
        CHECK(serial == SN);
        if (during) during();
        if (!works) {
            error = "no room";
            return false;
        }
        url = "https://files.example/x";
        return true;
    }
};

Route::Limits quick()
{
    Route::Limits l;
    l.pull_silence_ms = 30;
    l.follow_ms       = 1;
    l.follow_count    = 3;
    l.metadata_tries  = 2;
    return l;
}

struct Print
{
    TempDir     t;
    FakeSession session;
    FakeStorage storage;
    Route::Job  job;
    int         arrived { 0 };
    Print()
    {
        job.serial         = SN;
        job.printer_name   = "Workshop U1";
        job.path           = t.write("Bracket.gcode", "G28\n");
        job.filename       = "Bracket.gcode";
        job.mapping_script = "MAP";
    }
    Route::Outcome run(const Route::Limits& l = quick())
    {
        return Route::run_print(job, session, storage, {}, [this]() { ++arrived; }, l);
    }
};

// The hub's rows: the Device tab's connect, with what the printer behind it says (describe_row).
json connect_row(const std::string& status = "standby", WL::Time at = NOW - 2)
{
    return json{ { "id", "connect" }, { "kind", "connect" }, { "name", "Workshop U1" }, { "model", "Snapmaker U1" }, { "model_key", "Snapmaker U1" },
                 { "via", "cloud" }, { "lan_id", "sm:" + SN }, { "online", true }, { "stale", false }, { "instance", 4242 },
                 { "cloud",
                   { { "serial", SN }, { "status_at", at }, { "watched", true }, { "status", status }, { "task", "last.gcode" },
                     { "toolheads",
                       { { { "index", 0 }, { "type", "PLA" }, { "color", "#FF0000" }, { "loaded", true }, { "nozzle", 0.4 } } } } } } };
}

json lan_row(bool online)
{
    return json{ { "id", "sm:" + SN }, { "kind", "snapmaker" }, { "name", "Left U1" }, { "model", "Snapmaker U1" }, { "online", online },
                 { "watched", online }, { "status", "standby" }, { "status_at", NOW - 2 }, { "task", "last.gcode" }, { "stale", false } };
}

json routed(json rows)
{
    WL::apply_cloud_routes(rows);
    return rows;
}

json add_body(const std::string& file, const json& target)
{
    return json{ { "rev", 0 },
                 { "file", file },
                 { "job", { { "title", "Bracket" }, { "sliced_for", { { "printer_model", "Snapmaker U1" }, { "nozzles", { 0.4 } } } },
                            { "target", target }, { "start", "manual" } } } };
}

} // namespace

TEST_CASE("cloud route: a query string becomes the session's query", "[WorkList]")
{
    const json q = Route::query_params("print_stats&led%20cavity_led&toolhead=axis_minimum,axis_maximum");
    CHECK(q["objects"]["print_stats"].is_null());
    CHECK(q["objects"]["led cavity_led"].is_null());
    CHECK(q["objects"]["toolhead"] == json::array({ "axis_minimum", "axis_maximum" }));
    CHECK(Route::query_params(SnapmakerLan::status_query())["objects"].contains("print_task_config"));
}

TEST_CASE("cloud route: what the printer says is read as the LAN's answer is", "[WorkList]")
{
    FakeSession        s;
    const Route::State st = Route::read_state(s, SN, 10);
    REQUIRE(st.answered);
    CHECK(st.st.state == "standby");
    REQUIRE(st.heads.size() == 2);
    CHECK(st.heads[0].type == "PLA");
    CHECK(st.heads[0].nozzle == Approx(0.4));
    CHECK(Route::not_ready(st, "U1").empty());

    s.silent["printer.objects.query"] = Route::Sent::NoAnswer;
    const Route::State none = Route::read_state(s, SN, 10);
    CHECK_FALSE(none.answered);
    CHECK(Route::not_ready(none, "U1").find("not known") != std::string::npos);

    // An answer that does not say what the printer is doing is not "idle".
    FakeSession mute;
    mute.answers["printer.objects.query"] = { { "data", { { "status", json::object() } } } };
    const Route::State quiet = Route::read_state(mute, SN, 10);
    CHECK(quiet.answered);
    CHECK(quiet.heads.empty());
    CHECK_FALSE(Route::not_ready(quiet, "U1").empty());
}

TEST_CASE("cloud route: a print goes up, is fetched, mapped and started once", "[WorkList]")
{
    Print                p;
    const Route::Outcome o = p.run();
    CHECK(o.ok);
    CHECK(o.error.empty());
    CHECK(o.on_printer);
    CHECK(o.filename == "Bracket.gcode");
    CHECK(o.printer_state == "printing");
    CHECK(p.arrived == 1);
    CHECK(p.storage.puts == 1);
    const json pull = p.session.params_of("server.files.pull");
    CHECK(pull["auto_start"] == false); // the printer never starts it by itself
    CHECK(pull["size"] == 4);
    CHECK(p.session.params_of("printer.gcode.script")["script"] == "MAP");
    CHECK(p.session.params_of("printer.print.start")["filename"] == "Bracket.gcode");
    CHECK(p.session.count("printer.print.start") == 1);
    CHECK_FALSE(p.session.listener); // no longer watching
}

TEST_CASE("cloud route: another printer on the Device tab stops it before anything starts", "[WorkList]")
{
    Print p;
    SECTION("before the upload")
    {
        p.session.sn = "U1-0002";
        const Route::Outcome o = p.run();
        CHECK(o.returned);
        CHECK(p.storage.puts == 0);
    }
    SECTION("the session is gone")
    {
        p.session.sn = "";
        CHECK(p.run().returned);
        CHECK(p.storage.puts == 0);
    }
    SECTION("while the file goes up")
    {
        p.storage.during = [&]() { p.session.sn = "U1-0002"; };
        CHECK(p.run().returned);
        CHECK(p.session.count("server.files.pull") == 0);
    }
    SECTION("at the toolhead map")
    {
        p.session.switch_on = "printer.gcode.script";
        CHECK(p.run().returned);
    }
    SECTION("at the very start")
    {
        p.session.switch_on = "printer.print.start";
        const Route::Outcome o = p.run();
        CHECK(o.returned);
        CHECK_FALSE(o.start_in_doubt);
        CHECK(o.error.find("Workshop U1") != std::string::npos);
    }
    CHECK(p.session.count("printer.print.start") == 0);
}

TEST_CASE("cloud route: what stops a print without starting it", "[WorkList]")
{
    Print p;
    SECTION("busy: nothing is sent")
    {
        p.session.state = "printing";
        CHECK(p.run().error.find("nothing was sent") != std::string::npos);
        CHECK(p.storage.puts == 0);
    }
    SECTION("no answer about its state: nothing is sent")
    {
        p.session.silent["printer.objects.query"] = Route::Sent::NoAnswer;
        CHECK_FALSE(p.run().ok);
        CHECK(p.storage.puts == 0);
    }
    SECTION("busy after the upload")
    {
        p.storage.during = [&]() { p.session.state = "printing"; };
        const Route::Outcome o = p.run();
        CHECK(o.on_printer);
        CHECK_FALSE(o.ok);
    }
    SECTION("the upload fails")
    {
        p.storage.works = false;
        CHECK(p.run().error == "no room");
        CHECK(p.session.count("server.files.pull") == 0);
    }
    SECTION("the download fails")
    {
        p.session.pull_news = json::array({ { { "state", "downloading" }, { "percent", 40 } }, { { "state", "check_error" } } });
        CHECK(p.run().error.find("could not fetch") != std::string::npos);
    }
    SECTION("the download says nothing")
    {
        p.session.pull_news = json::array();
        CHECK(p.run().error.find("did not say that it has the file") != std::string::npos);
    }
    SECTION("another printer's news are not ours")
    {
        p.session.news_from = "U1-0002";
        CHECK_FALSE(p.run().ok);
    }
    SECTION("the file there is another one")
    {
        p.session.size = 5;
        CHECK(p.run().error.find("not the one that was sent") != std::string::npos);
    }
    SECTION("the printer cannot say what it has")
    {
        p.session.silent["server.files.metadata"] = Route::Sent::NoAnswer;
        CHECK(p.run().error.find("did not confirm the file") != std::string::npos);
        CHECK(p.session.count("server.files.metadata") == 2);
    }
    SECTION("it says it started a print by itself: a person has to look")
    {
        p.session.pull_news = json::array({ { { "state", "started" } } });
        const Route::Outcome o = p.run();
        CHECK(o.start_in_doubt);
        CHECK_FALSE(o.returned);
    }
    SECTION("the toolhead map is not confirmed")
    {
        p.session.silent["printer.gcode.script"] = Route::Sent::NoAnswer;
        CHECK_FALSE(p.run().ok);
    }
    SECTION("it took too long")
    {
        Route::Limits l = quick();
        l.total_ms      = -1;
        CHECK(p.run(l).error.find("too long") != std::string::npos);
    }
    CHECK(p.session.count("printer.print.start") == 0);
}

TEST_CASE("cloud route: a start without a clear answer is in doubt and never repeated", "[WorkList]")
{
    Print p;
    SECTION("no answer") { p.session.silent["printer.print.start"] = Route::Sent::NoAnswer; }
    SECTION("an error") { p.session.answers["printer.print.start"] = { { "error", { { "message", "busy" } } } }; }
    SECTION("the printer ends in an error") { p.session.after_start = "error"; }
    const Route::Outcome o = p.run();
    CHECK_FALSE(o.ok);
    CHECK(o.start_in_doubt);
    CHECK_FALSE(o.returned);
    CHECK(p.session.count("printer.print.start") == 1);
}

TEST_CASE("cloud route: storing a file under the account", "[WorkList]")
{
    struct Call
    {
        std::string                        method, url, body;
        std::map<std::string, std::string> headers;
    };
    TempDir           t;
    std::vector<Call> calls;
    std::string       url, error;
    std::map<std::string, Route::HttpAnswer> replies;
    auto call = [&](const std::string& m, const std::string& u, const std::map<std::string, std::string>& h, const std::string& b) {
        calls.push_back({ m, u, b, h });
        for (const auto& r : replies)
            if (u.size() >= r.first.size() && u.compare(u.size() - r.first.size(), r.first.size(), r.first) == 0) return r.second;
        return Route::HttpAnswer();
    };
    auto answer = [](const json& data, int code = 200) {
        Route::HttpAnswer a;
        a.status = 201; // what the service sends for a POST that went well
        a.body   = json{ { "code", code }, { "msg", "no" }, { "data", data } }.dump();
        return a;
    };
    Route::AccountStorage storage("https://api.example/api", "tok", call);
    CHECK(Route::base64_sha256("abc") == "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=");
    CHECK(Route::etag_of("HTTP/1.1 200 OK\r\nETag: \"abc\"\r\nX: y\r\n") == "abc");
    CHECK(Route::etag_of("X: y\r\n").empty());

    // The account's printers: the upload names the printer by the account's id, never by the serial.
    replies["/device/list"] = answer(json::array({ { { "deviceId", "other" }, { "sn", "ELSE" } }, { { "deviceId", 4711 }, { "sn", SN } } }));

    SECTION("one piece")
    {
        replies["/upload/create"]    = answer({ { "url", "https://s3.example/one" }, { "method", "PUT" } });
        replies["/one"].status       = 200;
        replies["/upload/completed"] = answer({ { "url", "https://s3.example/get" } });
        REQUIRE(storage.put(t.write("a.gcode", "abc"), "a.gcode", SN, {}, url, error));
        CHECK(url == "https://s3.example/get");
        REQUIRE(calls.size() == 4);
        CHECK(calls[0].url == "https://api.example/api/user/device/list");
        CHECK(calls[0].headers.at("Authorization") == "Bearer tok");
        CHECK(calls[1].headers.at("Authorization") == "Bearer tok");
        const json create = json::parse(calls[1].body);
        CHECK(create["checkSum"] == "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=");
        CHECK(create["deviceId"] == "4711");
        CHECK_FALSE(create.contains("uploadParts"));
        CHECK(calls[2].method == "PUT");
        CHECK(calls[2].body == "abc");
        CHECK(calls[2].headers.count("Authorization") == 0); // the token never leaves for the storage host
        CHECK(json::parse(calls[3].body) == create);
    }
    SECTION("in parts")
    {
        const std::string big(Route::PART_SIZE + 3, 'x');
        replies["/upload/create"] = answer({ { "uploadId", "u1" }, { "method", "PUT" },
                                             { "uploadParts", { { { "partNumber", 1 }, { "url", "https://s3.example/p1" } },
                                                                { { "partNumber", 2 }, { "url", "https://s3.example/p2" } } } } });
        for (const char* p : { "/p1", "/p2" }) {
            replies[p].status  = 200;
            replies[p].headers = std::string("ETag: \"") + (p + 1) + "\"\r\n";
        }
        replies["/upload/completed"] = answer({ { "filePath", "https://s3.example/get" } });
        const std::string path = t.write("b.gcode", big);
        SECTION("all arrive")
        {
            REQUIRE(storage.put(path, "b.gcode", SN, {}, url, error));
            REQUIRE(calls.size() == 5);
            CHECK(calls[2].body.size() == Route::PART_SIZE);
            CHECK(calls[3].body == "xxx");
            const json done = json::parse(calls[4].body);
            CHECK(done["deviceId"] == "4711");
            CHECK(done["uploadId"] == "u1");
            CHECK(done["uploadParts"][1]["etag"] == "p2");
            CHECK_FALSE(done.contains("method"));
        }
        SECTION("one does not: the upload is cancelled")
        {
            replies["/p2"].status = 500;
            CHECK_FALSE(storage.put(path, "b.gcode", SN, {}, url, error));
            CHECK(calls.back().url == "https://api.example/api/user/device/upload/cancel");
            CHECK(url.empty());
        }
    }
    SECTION("its own code decides, not which 2xx it comes with")
    {
        const std::string path = t.write("a.gcode", "abc");
        replies["/one"].status = 200;
        for (unsigned status : { 200u, 201u, 202u })
            for (int code : { 0, 200 }) {
                replies["/upload/create"]           = answer({ { "url", "https://s3.example/one" } }, code);
                replies["/upload/create"].status    = status;
                replies["/upload/completed"]        = answer({ { "url", "https://s3.example/get" } }, code);
                replies["/upload/completed"].status = status;
                url.clear();
                INFO("HTTP " << status << ", code " << code);
                CHECK(storage.put(path, "a.gcode", SN, {}, url, error));
                CHECK(url == "https://s3.example/get");
            }
        // A 2xx with a no, a session that is over, and a 2xx that is no answer of the service: nothing is stored.
        calls.clear();
        replies["/upload/create"] = answer(json(), 4001);
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("refused the file (4001)") != std::string::npos);
        replies["/upload/create"].body = R"({"code":"4002","msg":"no, tok"})"; // a text that is a number
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("(4002): no, ***") != std::string::npos);
        replies["/upload/create"] = answer(json(), 100001);
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("sign in again") != std::string::npos);
        replies["/upload/create"].body = "<html>";
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("could not read") != std::string::npos);
        replies["/upload/create"].status = 502;
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("(502)") != std::string::npos);
        for (const Call& c : calls)
            CHECK(c.method == "POST");
    }
    SECTION("the account does not list the printer: nothing is uploaded")
    {
        const std::string path = t.write("a.gcode", "abc");
        for (const json& rows : { json::array({ { { "deviceId", "other" }, { "sn", "ELSE" } } }), json::array({ { { "sn", SN } } }), json::array(), json() }) {
            calls.clear();
            replies["/device/list"] = answer(rows);
            CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
            CHECK(error.find("does not list this printer") != std::string::npos);
            CHECK(calls.size() == 1);
        }
    }
    SECTION("refused, signed out, no answer, a plain http address")
    {
        const std::string path = t.write("a.gcode", "abc");
        replies["/upload/create"] = answer(json(), 4001);
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("refused") != std::string::npos);
        replies["/upload/create"].status = 401;
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(error.find("sign in again") != std::string::npos);
        replies.clear();
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        replies["/upload/create"] = answer({ { "url", "http://s3.example/one" } });
        replies["/one"].status    = 200;
        CHECK_FALSE(storage.put(path, "a.gcode", SN, {}, url, error));
        CHECK(calls.back().method == "POST"); // nothing was sent there
    }
}

TEST_CASE("cloud route: the connect row is described only for the session's own printer", "[WorkList]")
{
    auto session = std::make_shared<FakeSession>();
    struct Restore
    {
        ~Restore() { Route::set_session_source({}); }
    } restore;
    Route::set_session_source([&]() -> std::shared_ptr<Route::Session> { return session; });
    json row = connect_row();
    row.erase("cloud");

    json other      = row;
    other["lan_id"] = "sm:U1-0002";
    Route::describe_row(other, true);
    CHECK_FALSE(other.contains("cloud"));
    json lan   = row;
    lan["via"] = "lan";
    Route::describe_row(lan, true);
    CHECK_FALSE(lan.contains("cloud"));
    json none = row;
    none.erase("lan_id");
    Route::describe_row(none, true);
    CHECK_FALSE(none.contains("cloud"));

    Route::describe_row(row, true);
    REQUIRE(row.contains("cloud"));
    CHECK(row["id"] == "connect"); // the phone's row is what it was
    CHECK(row["cloud"]["serial"] == SN);
    CHECK(row["cloud"]["print_status"] == "standby");
    CHECK(row["cloud"]["toolheads"].size() == 2);
    CHECK(Route::name_of(SN) == "Workshop U1");
    // Polled again at once: the same answer, no second question.
    Route::describe_row(row, true);
    CHECK(session->count("printer.objects.query") == 1);
}

TEST_CASE("work list cloud route: one printer, by its serial, and the LAN wins", "[WorkList]")
{
    json rows = routed(json::array({ connect_row() }));
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["id"] == "sm:" + SN);
    WL::Printer p = WL::printer_from_row(rows[0], NOW);
    CHECK(p.cloud_route);
    CHECK(WL::capability(p).can_send);

    rows = routed(json::array({ connect_row(), lan_row(false) })); // the card does not answer
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["id"] == "sm:" + SN);
    CHECK(rows[0]["name"] == "Left U1");
    CHECK(rows[0]["route"] == "cloud");

    // The same when the window had put the connection into the card (U1AccountRows::fold_connect).
    json card             = lan_row(false);
    card["instance"]      = 77;
    card["cloud_connect"] = connect_row();
    card["cloud_connect"].erase("stale");
    card["cloud_connect"].erase("instance");
    rows = routed(json::array({ card }));
    REQUIRE(rows.size() == 1);
    CHECK(rows[0]["id"] == "sm:" + SN);
    CHECK(rows[0]["name"] == "Left U1");
    CHECK(rows[0]["route"] == "cloud");
    CHECK(rows[0]["instance"] == 77);
    CHECK_FALSE(rows[0].contains("cloud_connect"));

    rows = routed(json::array({ connect_row(), lan_row(true) }));
    REQUIRE(rows.size() == 2);
    CHECK(rows[0]["id"] == "connect"); // never a target
    CHECK_FALSE(WL::printer_from_row(rows[1], NOW).cloud_route);

    // No serial, another serial's answer, no answer, not the cloud: no target.
    json bad = connect_row();
    bad.erase("lan_id");
    CHECK(routed(json::array({ bad }))[0]["id"] == "connect");
    bad                    = connect_row();
    bad["cloud"]["serial"] = "U1-0002";
    CHECK(routed(json::array({ bad }))[0]["id"] == "connect");
    bad = connect_row();
    bad.erase("cloud");
    CHECK(routed(json::array({ bad }))[0]["id"] == "connect");
    bad        = connect_row();
    bad["via"] = "lan";
    CHECK(routed(json::array({ bad }))[0]["id"] == "connect");
}

TEST_CASE("work list cloud route: a pool takes the printer; unreachable is said as it is", "[WorkList]")
{
    WL::Document d;
    WL::Job      j;
    j.id           = "p1";
    j.model        = "Snapmaker U1";
    j.target_model = "Snapmaker U1";
    j.nozzles      = { 0.4 };
    WL::Pool pool  = WL::resolve_pool(j, routed(json::array({ connect_row() })), d, NOW);
    CHECK(pool.printer == "sm:" + SN);
    CHECK_FALSE(pool.needs_address);

    json off = connect_row();
    off.erase("cloud");
    pool = WL::resolve_pool(j, routed(json::array({ off })), d, NOW);
    CHECK(pool.printer.empty());
    CHECK(pool.needs_address);
    CHECK(pool.text.find("cannot be reached through the Snapmaker cloud right now") != std::string::npos);
}

TEST_CASE("work list cloud route: never by itself, and not for the hidden dispatcher", "[WorkList]")
{
    const json     row = routed(json::array({ connect_row() }))[0];
    WL::Printer    p   = WL::printer_from_row(row, NOW);
    WL::Job        j;
    j.id             = "a1";
    j.model          = "Snapmaker U1";
    j.target_printer = p.id;
    j.auto_start     = true;
    j.nozzles        = { 0.4 };
    WL::Rule rule;
    rule.auto_start = true;
    WL::Context ctx;
    ctx.now                = NOW;
    ctx.paused             = false;
    ctx.executor_available = true;
    const WL::PlateToken token = WL::make_token(p, "desktop", NOW - 1);
    const WL::Compat     ok { WL::Check::Ok, WL::Check::Ok, WL::Check::Ok };
    CHECK_FALSE(WL::auto_rollout(p));
    CHECK(WL::manual_only_reason(p).find("Snapmaker cloud") != std::string::npos);
    CHECK(WL::decide(j, p, rule, &token, ok, ctx, WL::Trigger::Auto).reason == WL::Block::CloudRoute);
    CHECK(WL::decide(j, p, rule, &token, ok, ctx, WL::Trigger::Manual).start);
    CHECK(WL::wait_text(WL::Block::CloudRoute, "Workshop U1").find("by hand") != std::string::npos);
    CHECK(WL::block_from_name("cloud_route") == WL::Block::CloudRoute);
    // The same with every window closed: nothing for the hidden dispatcher, whatever the switch says.
    // The row the LAN gave would have been.
    for (const bool cloud : { true, false }) {
        json r             = cloud ? row : lan_row(true);
        r["toolheads"]     = row["toolheads"];
        WL::Document   d;
        d.paused           = false;
        d.jobs             = { j };
        d.jobs[0].filaments = { WL::Filament{ 0, "PLA", "#FF0000", 5 } };
        d.rules[p.id]      = rule;
        const std::vector<WL::PrinterView> views { WL::printer_view(r, NOW, NOW - 3600) };
        d.tokens[p.id]     = WL::make_token(views[0].p, "desktop", NOW - 1);
        WL::Context closed = ctx;
        closed.executor_available = false;
        CHECK(WorkListDispatcher::jobs_needing_window(d, WL::plan_auto(d, views, closed), views, NOW, 600).size() == (cloud ? 0u : 1u));
    }
    // An old answer is no knowledge.
    WL::Printer old = WL::printer_from_row(routed(json::array({ connect_row("standby", NOW - 45) }))[0], NOW);
    CHECK(WL::decide(j, old, rule, &token, ok, ctx, WL::Trigger::Manual).reason == WL::Block::StatusUnknown);

    // The switch cannot be turned on over this route.
    TempDir   t;
    WL::Store s(t.store());
    s.load(NOW);
    const json on { { "rev", 0 }, { "auto_start", true }, { "acknowledged", true } };
    CHECK(s.set_rule(p.id, on, row, "desktop", NOW).body["code"] == "manual_only");
}

TEST_CASE("work list cloud route: only a send can be given back", "[WorkList]")
{
    for (const WL::State st : { WL::State::Queued, WL::State::Printing, WL::State::Unknown, WL::State::Done }) {
        WL::Job j;
        j.state = st;
        CHECK_FALSE(WL::apply(j, WL::Event::SendReturned, WL::EventArgs()));
        CHECK(j.state == st);
    }
    WL::Job sending;
    sending.state      = WL::State::Sending;
    sending.attempt.id = "a1";
    CHECK_FALSE(WL::apply(sending, WL::Event::Requeue, WL::EventArgs())); // a person's "Queue again" cannot
    CHECK(WL::apply(sending, WL::Event::SendReturned, WL::EventArgs()));
    CHECK(sending.state == WL::State::Queued);
    CHECK(sending.attempt.id.empty());
}

TEST_CASE("work list cloud route: a start needs the sheet that said so; a lost route gives the job back", "[WorkList]")
{
    TempDir           t;
    const std::string file = t.write("Bracket.gcode", "G28\n");
    WL::Store         s(t.store());
    s.load(NOW);
    const json        row = routed(json::array({ connect_row() }))[0];
    const std::string id  = s.add(add_body(file, { { "printer", "sm:" + SN } }), row, "desktop", NOW).body["id"];
    json              body { { "rev", s.snapshot().rev }, { "confirm", true }, { "plate_clear", true } };
    CHECK(s.start(id, body, row, true, NOW).body["code"] == "cloud_route"); // the phone, or a sheet read over the LAN
    CHECK(s.snapshot().jobs[0].state == WL::State::Queued);

    body["route"] = "cloud";
    // Busy is busy over any route.
    CHECK(s.start(id, body, routed(json::array({ connect_row("printing") }))[0], true, NOW).body["code"] == "printer_busy");
    WL::Reply st = s.start(id, body, row, true, NOW);
    REQUIRE(st.status == 200);
    CHECK(st.body["printer"] == "sm:" + SN);
    const WL::Reply rd = s.redeem(json{ { "ticket", st.body["ticket"] } }, NOW);
    REQUIRE(rd.status == 200);
    CHECK(rd.body["route"] == "cloud");

    SECTION("the Device tab went to another printer")
    {
        REQUIRE(s.outcome(id, { { "attempt", st.body["attempt"] }, { "result", "returned" }, { "error", "Not started: gone" }, { "archive_id", "x" } }, NOW + 5).status == 200);
        const WL::Job j = s.snapshot().jobs[0];
        CHECK(j.state == WL::State::Queued);
        CHECK(j.attempt.error == "Not started: gone");
        CHECK(j.attempt.archive_id.empty());
        CHECK_FALSE(s.dispatch_running(NOW + 5));
        CHECK_FALSE(s.payload_path(id).empty());
        // The page reads the reason from the list, after a hub restart too.
        CHECK(s.list(NOW + 5, json::array({ row })).body["jobs"][0]["attempt"]["error"] == "Not started: gone");
        WL::Store again_loaded(t.store());
        again_loaded.load(NOW + 6);
        CHECK(again_loaded.list(NOW + 6).body["jobs"][0]["attempt"]["error"] == "Not started: gone");
        // The next Start works, over the LAN too: the same printer, the same lane. A LAN start asks for no route.
        json again   = body;
        again["rev"] = s.snapshot().rev;
        again.erase("route");
        const WL::Reply lan = s.start(id, again, lan_row(true), true, NOW + 6);
        REQUIRE(lan.status == 200);
        CHECK(s.redeem(json{ { "ticket", lan.body["ticket"] } }, NOW + 6).body["route"] == "");
    }
    SECTION("a lost start is Unknown and pauses the lane")
    {
        REQUIRE(s.outcome(id, { { "attempt", st.body["attempt"] }, { "result", "lost" } }, NOW + 5).status == 200);
        CHECK(s.snapshot().jobs[0].state == WL::State::Unknown);
        CHECK(s.snapshot().rules.at("sm:" + SN).lane_paused);
    }
    SECTION("followed through the session; no guess when it goes away; finished over the LAN")
    {
        REQUIRE(s.outcome(id, { { "attempt", st.body["attempt"] }, { "result", "sent" }, { "file", "Bracket.gcode" } }, NOW + 5).status == 200);
        json printing             = connect_row("printing", NOW + 10);
        printing["cloud"]["task"] = "Bracket.gcode";
        s.observe_printers(routed(json::array({ printing })), NOW + 10);
        CHECK(s.snapshot().jobs[0].attempt.seen_printing);
        CHECK(s.follows_through_cloud(routed(json::array({ printing }))));
        CHECK_FALSE(s.follows_through_cloud(json::array({ lan_row(true) })));
        json gone = connect_row();
        gone.erase("cloud");
        s.observe_printers(routed(json::array({ gone })), NOW + 60);
        CHECK(s.snapshot().jobs[0].state == WL::State::Printing);
        json done         = lan_row(true);
        done["status"]    = "complete";
        done["task"]      = "Bracket.gcode";
        done["status_at"] = NOW + 90;
        s.observe_printers(json::array({ done }), NOW + 90);
        CHECK(s.snapshot().jobs.empty());
    }
}
