// Send to multiACE (docs/wiki/U1-multiACE.md, step 2): the request EdgeSlicer builds for multiACE's slicer inbox and
// what each answer means to the person. No printer and no network: every case runs against a fake transport that
// records the requests and plays back the replies multiACE documents (200 / 400 / 404 / 409 / 413, no answer).

#include <catch2/catch.hpp>

#include "slic3r/Utils/MultiAceSend.hpp"

#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::MultiAce;

namespace {

// Plays back one reply per request, in order, and keeps the requests.
struct FakeMultiAce
{
    std::vector<Reply>   replies;
    std::vector<Request> seen;
    size_t               next { 0 };

    Transport transport()
    {
        return [this](const Request& r, const UploadProgressFn& progress) -> Reply {
            seen.push_back(r);
            if (r.method == Request::Method::Post && progress) {
                bool cancel = false;
                progress(50, 100, cancel);
                if (cancel) {
                    Reply c;
                    c.cancelled = true;
                    c.error     = "Callback aborted";
                    return c;
                }
            }
            return next < replies.size() ? replies[next++] : Reply{};
        };
    }
};

Reply reply(unsigned status, const std::string& body = {})
{
    Reply r;
    r.status = status;
    r.body   = body;
    return r;
}

Reply no_answer(const std::string& error)
{
    Reply r;
    r.error = error;
    return r;
}

const char* const PROBE_EMPTY = R"({"pending": false, "name": null, "size": 0, "ts": 0})";

} // namespace

// ------------------------------------------------------------ addresses ----

TEST_CASE("multiACE origin: a bare host becomes an http origin, a URL keeps scheme and port", "[MultiAce]")
{
    CHECK(origin_of("192.168.1.50") == "http://192.168.1.50");
    CHECK(origin_of("  192.168.1.50  ") == "http://192.168.1.50");
    CHECK(origin_of("u1.local") == "http://u1.local");
    CHECK(origin_of("http://192.168.1.50/") == "http://192.168.1.50");
    CHECK(origin_of("http://192.168.1.50/multiace/") == "http://192.168.1.50");
    CHECK(origin_of("HTTPS://u1.local:8443/x?y") == "https://u1.local:8443");
    CHECK(origin_of("http://user:pw@192.168.1.50") == "http://192.168.1.50"); // no credential is ever sent
    CHECK(origin_of("fe80::1") == "http://[fe80::1]");
    CHECK(origin_of("[fe80::1]:80") == "http://[fe80::1]:80");
}

TEST_CASE("multiACE origin: nothing usable gives an empty origin", "[MultiAce]")
{
    CHECK(origin_of("").empty());
    CHECK(origin_of("   ").empty());
    CHECK(origin_of("http://").empty());
    CHECK(origin_of("ftp://192.168.1.50").empty());
    CHECK(origin_of("192.168 .1.50").empty());
    CHECK(origin_of(":80").empty());
}

TEST_CASE("multiACE endpoints: the inbox and the preflight page", "[MultiAce]")
{
    CHECK(inbox_url("http://192.168.1.50") == "http://192.168.1.50/multiace/api/preflight/inbox");
    CHECK(preflight_page_url("http://192.168.1.50") == "http://192.168.1.50/multiace/");
}

TEST_CASE("multiACE addresses: bare hosts, cloud brokers and duplicates dropped, order kept", "[MultiAce]")
{
    const std::vector<std::string> sources = {
        "",                                               // nothing remembered
        "a1pr8yczi3n0se.iot.us-west-1.amazonaws.com:8883", // the Device tab's record of a cloud-bound U1
        "192.168.1.50:7125",                              // a print_host on Moonraker's port
        "192.168.1.50",                                   // the same printer from the LAN list
        "http://192.168.1.51/",                           // a URL
        "U1-Garage.local",
    };
    const std::vector<std::string> expected = { "192.168.1.50", "192.168.1.51", "U1-Garage.local" };
    CHECK(address_candidates(sources) == expected);
}

TEST_CASE("multiACE addresses: the typed address keeps its web port", "[MultiAce]")
{
    // The remembered [multiace] host comes first: a port the person typed (the fake server in tools/multiace_fake) stays,
    // so Send, Read and the Device tab reach the same server next time. Other sources stay bare hosts.
    CHECK(address_candidates({ "127.0.0.1:8765", "192.168.1.50:7125" }, 1) ==
          std::vector<std::string>{ "127.0.0.1:8765", "192.168.1.50" });
    CHECK(address_candidates({ "127.0.0.1:8765" }, 0) == std::vector<std::string>{ "127.0.0.1" });
    CHECK(address_candidates({ "http://127.0.0.1:8765/multiace/" }, 1) == std::vector<std::string>{ "127.0.0.1:8765" });
    CHECK(address_candidates({ "https://u1.local" }, 1) == std::vector<std::string>{ "https://u1.local" });
    CHECK(address_candidates({ "[::1]:8765" }, 1) == std::vector<std::string>{ "[::1]:8765" });
    CHECK(address_candidates({ "192.168.1.50" }, 1) == std::vector<std::string>{ "192.168.1.50" });
    // Moonraker's port is never multiACE's.
    CHECK(address_candidates({ "192.168.1.50:7125" }, 1) == std::vector<std::string>{ "192.168.1.50" });
    // Typed and listed printer: both kept when the ports differ, one when they are the same.
    CHECK(address_candidates({ "192.168.1.50:8080", "192.168.1.50" }, 1) ==
          std::vector<std::string>{ "192.168.1.50:8080", "192.168.1.50" });
    CHECK(address_candidates({ "192.168.1.50", "192.168.1.50:7125" }, 1) == std::vector<std::string>{ "192.168.1.50" });
    // An empty or cloud entry is still dropped.
    CHECK(address_candidates({ "", "192.168.1.51" }, 1) == std::vector<std::string>{ "192.168.1.51" });
    CHECK(address_candidates({ "a1pr8yczi3n0se.iot.us-west-1.amazonaws.com:8883" }, 1).empty());
    // The address the list gives back is one origin_of() reads with its port.
    CHECK(origin_of("127.0.0.1:8765") == "http://127.0.0.1:8765");
}

// -------------------------------------------------------------- file name ----

TEST_CASE("multiACE file name: a G-code name, no folder, never empty", "[MultiAce]")
{
    CHECK(inbox_file_name("Benchy_PLA_1h2m.gcode") == "Benchy_PLA_1h2m.gcode");
    CHECK(inbox_file_name("part.GCO") == "part.GCO");
    CHECK(inbox_file_name("part.g") == "part.g");
    CHECK(inbox_file_name("plate_1.gcode.3mf") == "plate_1.gcode");
    CHECK(inbox_file_name("plate_1.3mf") == "plate_1.gcode");
    CHECK(inbox_file_name("plate_1") == "plate_1.gcode");
    CHECK(inbox_file_name("prints/sub/cube.gcode") == "cube.gcode");
    CHECK(inbox_file_name("C:\\exports\\cube.gcode") == "cube.gcode");
    CHECK(inbox_file_name("a#b;c?.gcode") == "abc.gcode");
    CHECK(inbox_file_name("") == "plate_1.gcode");
    CHECK(inbox_file_name(".gcode") == "plate_1.gcode");
    CHECK(inbox_file_name("W\xC3\xBCrfel.gcode") == "W\xC3\xBCrfel.gcode"); // a UTF-8 name survives
}

// ---------------------------------------------------------------- requests ----

TEST_CASE("multiACE requests: probe is a GET, upload a multipart POST of field \"file\"", "[MultiAce]")
{
    const Request probe = probe_request("http://192.168.1.50");
    CHECK(probe.method == Request::Method::Get);
    CHECK(probe.url == "http://192.168.1.50/multiace/api/preflight/inbox");

    const Request up = upload_request("http://192.168.1.50", "C:/tmp/.EdgeSlicer.upload.1234", "plate_1.3mf");
    CHECK(up.method == Request::Method::Post);
    CHECK(up.url == "http://192.168.1.50/multiace/api/preflight/inbox");
    CHECK(up.field == "file");
    CHECK(up.file_path == "C:/tmp/.EdgeSlicer.upload.1234");
    CHECK(up.file_name == "plate_1.gcode");
}

// ------------------------------------------------------------------ detail ----

TEST_CASE("multiACE detail: JSON detail text, plain text, never HTML", "[MultiAce]")
{
    CHECK(detail_of(R"({"detail": "file already processed by multiACE"})") == "file already processed by multiACE");
    CHECK(detail_of(R"({"detail": [{"loc": ["body", "file"], "msg": "field required"}]})") == "field required");
    CHECK(detail_of(R"({"error": {"message": "boom"}})") == "boom");
    CHECK(detail_of(R"({"detail": 42})").empty());
    CHECK(detail_of(R"({"ok": false})").empty());
    CHECK(detail_of("File too large\r\n  limit 256 MB") == "File too large limit 256 MB");
    CHECK(detail_of("<html><head><title>413 Request Entity Too Large</title></head></html>").empty());
    CHECK(detail_of("  \n<!DOCTYPE html><html>404</html>").empty());
    CHECK(detail_of("").empty());
    const std::string longer(1000, 'x');
    CHECK(detail_of(longer).size() == 303); // 300 + "..."
}

// -------------------------------------------------------------- classifier ----

TEST_CASE("multiACE probe: 200 is an inbox, 404 none, no answer a network error", "[MultiAce]")
{
    Verdict v = classify_probe(reply(200, PROBE_EMPTY));
    CHECK(v.outcome == Outcome::Ok);
    CHECK_FALSE(v.pending);

    v = classify_probe(reply(200, R"({"pending": true, "name": "old_plate.gcode", "size": 123, "ts": 1})"));
    CHECK(v.outcome == Outcome::Ok);
    CHECK(v.pending);
    CHECK(v.pending_name == "old_plate.gcode");

    // A stock U1 without multiACE: the web server's own 404 page.
    v = classify_probe(reply(404, "<html><body>404 Not Found</body></html>"));
    CHECK(v.outcome == Outcome::NoInbox);
    CHECK(v.detail.empty());

    v = classify_probe(no_answer("curl:Couldn't connect to server"));
    CHECK(v.outcome == Outcome::NetworkError);
    CHECK(v.error == "curl:Couldn't connect to server");

    // Neither: the upload decides.
    CHECK(classify_probe(reply(405)).outcome == Outcome::Ok);
}

TEST_CASE("multiACE upload: each documented status has its own outcome", "[MultiAce]")
{
    Verdict v = classify_upload(reply(200, R"({"ok": true, "name": "cube.gcode", "size": 4096})"));
    CHECK(v.outcome == Outcome::Ok);
    CHECK(v.name == "cube.gcode");
    CHECK(v.size == 4096);

    v = classify_upload(reply(400, R"({"detail": "wrong extension"})"));
    CHECK(v.outcome == Outcome::BadFile);
    CHECK(v.detail == "wrong extension");

    v = classify_upload(reply(409, R"({"detail": "already processed by multiACE: send the original slicer export"})"));
    CHECK(v.outcome == Outcome::AlreadyProcessed);
    CHECK(v.detail == "already processed by multiACE: send the original slicer export");

    v = classify_upload(reply(413, R"({"detail": "file is 300 MB, limit 256 MB"})"));
    CHECK(v.outcome == Outcome::TooLarge);
    CHECK(v.detail == "file is 300 MB, limit 256 MB");

    v = classify_upload(reply(413, "<html><title>413 Request Entity Too Large</title></html>"));
    CHECK(v.outcome == Outcome::TooLarge);
    CHECK(v.detail.empty());

    CHECK(classify_upload(reply(404)).outcome == Outcome::NoInbox);
    CHECK(classify_upload(reply(500, "Internal Server Error")).outcome == Outcome::HttpError);
    CHECK(classify_upload(reply(200, R"({"ok": false, "detail": "disk full"})")).outcome == Outcome::HttpError);
    CHECK(classify_upload(no_answer("curl:Timeout was reached")).outcome == Outcome::NetworkError);
}

// -------------------------------------------------------- the conversation ----

TEST_CASE("multiACE send: probe first, then the upload, and the waiting file is reported", "[MultiAce]")
{
    FakeMultiAce fake;
    fake.replies = { reply(200, R"({"pending": true, "name": "old.gcode", "size": 1, "ts": 1})"),
                     reply(200, R"({"ok": true, "name": "cube.gcode", "size": 4096})") };
    Verdict      probe;
    int          progress_calls = 0;
    const Verdict v = send("http://192.168.1.50", "C:/tmp/up", "cube.gcode", fake.transport(),
                           [&](size_t, size_t, bool&) { ++progress_calls; }, &probe);
    CHECK(v.outcome == Outcome::Ok);
    CHECK(v.name == "cube.gcode");
    CHECK(probe.pending_name == "old.gcode");
    REQUIRE(fake.seen.size() == 2);
    CHECK(fake.seen[0].method == Request::Method::Get);
    CHECK(fake.seen[1].method == Request::Method::Post);
    CHECK(fake.seen[1].field == "file");
    CHECK(fake.seen[1].file_name == "cube.gcode");
    CHECK(progress_calls == 1);
}

TEST_CASE("multiACE send: no inbox (404 on the probe) uploads nothing", "[MultiAce]")
{
    FakeMultiAce fake;
    fake.replies = { reply(404, "<html>404</html>") };
    const Verdict v = send("http://192.168.1.50", "C:/tmp/up", "cube.gcode", fake.transport(), {});
    CHECK(v.outcome == Outcome::NoInbox);
    CHECK(fake.seen.size() == 1); // the file never went out
}

TEST_CASE("multiACE send: an unreachable printer uploads nothing", "[MultiAce]")
{
    FakeMultiAce fake;
    fake.replies = { no_answer("curl:Couldn't connect to server") };
    const Verdict v = send("http://192.168.1.50", "C:/tmp/up", "cube.gcode", fake.transport(), {});
    CHECK(v.outcome == Outcome::NetworkError);
    CHECK(fake.seen.size() == 1);
}

TEST_CASE("multiACE send: a cancelled upload is a cancel, not an error", "[MultiAce]")
{
    FakeMultiAce fake;
    fake.replies = { reply(200, PROBE_EMPTY) };
    const Verdict v = send("http://192.168.1.50", "C:/tmp/up", "cube.gcode", fake.transport(), [](size_t, size_t, bool& cancel) { cancel = true; });
    CHECK(v.outcome == Outcome::Cancelled);
}

// --------------------------------------------------------- the print host ----

TEST_CASE("multiACE host: the queue gets the mapped message, the GUI the notice and the page", "[MultiAce]")
{
    PrintHostUpload up;
    up.use_3mf     = false;
    up.source_path = "C:/tmp/.EdgeSlicer.upload.1";
    up.upload_path = "plate_1.gcode.3mf";

    SECTION("accepted")
    {
        FakeMultiAce fake;
        fake.replies = { reply(200, R"({"pending": true, "name": "old.gcode", "size": 1, "ts": 1})"),
                         reply(200, R"({"ok": true, "name": "plate_1.gcode", "size": 10})") };
        Host        host("http://192.168.1.50", fake.transport());
        std::string page;
        wxString    notice;
        host.on_accepted = [&](const wxString& text, const std::string& url) {
            notice = text;
            page   = url;
        };
        std::vector<wxString> errors;
        CHECK(host.upload(up, {}, [&](wxString e) { errors.push_back(e); }, {}));
        CHECK(errors.empty());
        CHECK(page == "http://192.168.1.50/multiace/");
        CHECK(notice.ToStdString().find("plate_1.gcode") != std::string::npos);
        CHECK(notice.ToStdString().find("old.gcode") != std::string::npos); // the replaced file is named
        REQUIRE(fake.seen.size() == 2);
        CHECK(fake.seen[1].file_name == "plate_1.gcode");
        CHECK(std::string(host.get_name()) == "multiACE");
        CHECK(host.get_host() == "http://192.168.1.50");
    }

    SECTION("409 carries the server's detail into the error")
    {
        FakeMultiAce fake;
        fake.replies = { reply(200, PROBE_EMPTY), reply(409, R"({"detail": "processed by multiACE 1.97"})") };
        Host                  host("http://192.168.1.50", fake.transport());
        bool                  accepted = false;
        host.on_accepted = [&](const wxString&, const std::string&) { accepted = true; };
        std::vector<wxString> errors;
        CHECK_FALSE(host.upload(up, {}, [&](wxString e) { errors.push_back(e); }, {}));
        CHECK_FALSE(accepted);
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].ToStdString().find("processed by multiACE 1.97") != std::string::npos);
        CHECK(errors[0].ToStdString().find("original export") != std::string::npos);
    }

    SECTION("no multiACE on the printer")
    {
        FakeMultiAce fake;
        fake.replies = { reply(404) };
        Host                  host("http://192.168.1.50", fake.transport());
        std::vector<wxString> errors;
        CHECK_FALSE(host.upload(up, {}, [&](wxString e) { errors.push_back(e); }, {}));
        REQUIRE(errors.size() == 1);
        CHECK(errors[0].ToStdString().find("http://192.168.1.50") != std::string::npos);
        CHECK(errors[0].ToStdString().find("not installed") != std::string::npos);
    }

    SECTION("a cancel reports nothing")
    {
        FakeMultiAce fake;
        fake.replies = { reply(200, PROBE_EMPTY) };
        Host                  host("http://192.168.1.50", fake.transport());
        std::vector<wxString> errors;
        CHECK_FALSE(host.upload(up, [](Http::Progress, bool& cancel) { cancel = true; }, [&](wxString e) { errors.push_back(e); }, {}));
        CHECK(errors.empty());
    }

    SECTION("test() is the probe")
    {
        FakeMultiAce fake;
        fake.replies = { reply(404) };
        Host     host("http://192.168.1.50", fake.transport());
        wxString msg;
        CHECK_FALSE(host.test(msg));
        CHECK_FALSE(msg.IsEmpty());
        REQUIRE(fake.seen.size() == 1);
        CHECK(fake.seen[0].method == Request::Method::Get);
    }
}

TEST_CASE("multiACE host: every outcome but Ok has a message", "[MultiAce]")
{
    Host host("http://192.168.1.50", [](const Request&, const UploadProgressFn&) { return Reply{}; });
    for (Outcome o : { Outcome::NoInbox, Outcome::BadFile, Outcome::AlreadyProcessed, Outcome::TooLarge, Outcome::NetworkError,
                       Outcome::HttpError, Outcome::Cancelled }) {
        Verdict v;
        v.outcome = o;
        v.status  = 500;
        CHECK_FALSE(host.message_for(v).IsEmpty());
    }
    Verdict ok;
    ok.outcome = Outcome::Ok;
    CHECK(host.message_for(ok).IsEmpty());
}
