#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/Utils/HubMoonrakerThumb.hpp"

#include <algorithm>
#include <functional>

using namespace Slic3r::GUI::RemoteHub::Testing;

// The hub's /printers/<id>/thumbnail.png and the row's `thumbnail` URL. Synthetic printer ids only.

TEST_CASE("Job thumbnail: a Bambu subtask_name matches the archived .gcode.3mf name", "[HubJobThumbnail]")
{
    CHECK(same_job_name("Dragon-Egg_plate_2", "Dragon-Egg_plate_2.gcode.3mf"));
    CHECK(same_job_name("Dragon-Egg_plate_2.3mf", "Dragon-Egg_plate_2.gcode.3mf"));
    CHECK(same_job_name("cube.gcode", "cube.gcode"));
    CHECK(same_job_name(" Cube ", "cube.3mf"));
    CHECK_FALSE(same_job_name("", ""));
    CHECK_FALSE(same_job_name("cube", "cube_plate_2.gcode.3mf"));
}

TEST_CASE("Job thumbnail: only the running job's picture, never the previous job's", "[HubJobThumbnail]")
{
    const std::vector<ArchiveRecord> recs = {
        { "PRN-A", "r1", "benchy.gcode.3mf", "a_benchy.gcode.3mf", 100 },
        { "PRN-A", "r2", "cube.gcode.3mf", "a_cube.gcode.3mf", 200 },
        { "PRN-A", "r3", "benchy.gcode.3mf", "a_benchy.gcode.3mf", 300 }, // benchy sent again, later
        { "PRN-B", "r4", "egg_plate_2.gcode.3mf", "b_egg.gcode.3mf", 150 },
    };
    std::map<std::string, std::string> jobs = { { "PRN-A", "benchy" }, { "PRN-B", "egg_plate_2" } };
    std::map<std::string, std::string> got  = pick_job_thumbnails(recs, jobs);
    CHECK(got["PRN-A"] == "r3"); // the newest record of that job
    CHECK(got["PRN-B"] == "r4");

    // PRN-A now runs a job this PC never sent: no picture (it used to fall back to r3).
    jobs["PRN-A"] = "sent_from_the_phone";
    got           = pick_job_thumbnails(recs, jobs);
    CHECK(got.count("PRN-A") == 0);

    // Idle, or a printer that has not reported: no picture either.
    jobs["PRN-A"] = "";
    CHECK(pick_job_thumbnails(recs, jobs).count("PRN-A") == 0);
    CHECK(pick_job_thumbnails(recs, {}).empty());
}

// The owner's rows of 2026-10-26, as name shapes: the archive held the project's plates as sent to
// other printers, and the Bambu printers ran them under the names a Bambu send gives a job.
TEST_CASE("Job thumbnail: a Bambu send's sanitised project_plate name finds the plate", "[HubJobThumbnail]")
{
    CHECK(same_job_name("Dragon-Egg_120_(X1C)(1)_plate_2.3mf", "Dragon-Egg_120%(X1C)(1)_plate_2.gcode"));
    CHECK(same_job_name("Dragon_Egg_-_Seamless_+_Twist-Click", "Dragon_Egg_-_Seamless_+_Twist-Click.gcode.3mf"));
    CHECK(same_job_name("PolyLite_PETG", "PolyLite PETG"));

    ArchiveRecord plate2;
    plate2.title = "Dragon-Egg_120%(X1C)(1)";
    plate2.plate = 1; // 0-based: the project's plate 2
    CHECK(same_project_plate("Dragon-Egg_120_(X1C)(1)_plate_2.3mf", plate2));
    CHECK_FALSE(same_project_plate("Dragon-Egg_120_(X1C)(1)_plate_3.3mf", plate2));
    CHECK_FALSE(same_project_plate("Dragon-Egg_120_(X1C)(1).3mf", plate2)); // a one-plate name, not plate 2

    ArchiveRecord bottom;
    bottom.title      = "Dragon-Egg_120%(X1C)(1)";
    bottom.plate      = 0;
    bottom.plate_name = "Bottom";
    CHECK(same_project_plate("Dragon-Egg_120_(X1C)(1)_Bottom.3mf", bottom));
    CHECK(same_project_plate("Dragon-Egg_120_(X1C)(1)_plate_1.3mf", bottom));
    CHECK_FALSE(same_project_plate("Dragon-Egg_120_(X1C)(1)_Top.3mf", bottom));

    ArchiveRecord single;
    single.title = "Cube";
    single.plate = 0;
    CHECK(same_project_plate("Cube.3mf", single));

    // A different project that only shares a prefix is never matched.
    ArchiveRecord zephyra;
    zephyra.title = "Zephyra-Snake_Multicolor_v1.1(1)";
    zephyra.plate = 1;
    CHECK_FALSE(same_project_plate("Zephyra-Snake_Multicolor_PETG_plate_2.3mf", zephyra));
}

TEST_CASE("Job thumbnail: the matching order - this printer by name, by plate, then another printer", "[HubJobThumbnail]")
{
    auto rec = [](const char* printer, const char* id, const char* sent, long long t, const char* title, int plate,
                  const char* plate_name) {
        ArchiveRecord r;
        r.printer = printer; r.id = id; r.sent_name = sent; r.file = std::string("x_") + sent; r.time = t;
        r.title = title; r.plate = plate; r.plate_name = plate_name;
        return r;
    };
    const std::vector<ArchiveRecord> recs = {
        rec("H2S", "h2s-bottom", "Dragon_Egg_-_Seamless_+_Twist-Click.gcode.3mf", 100, "Dragon-Egg_120%(X1C)(1)", 0, "Bottom"),
        rec("CC-1", "cc-plate2-old", "ECC_0.4_Dragon-Egg_120%(X1C)(1)_PolyLite PETG _0.28_10h46m.gcode", 200, "Dragon-Egg_120%(X1C)(1)", 1, ""),
        rec("CC-2", "cc-plate2-new", "Dragon-Egg_120%(X1C)(1)_plate_2.gcode", 300, "Dragon-Egg_120%(X1C)(1)", 1, ""),
        rec("U1-A", "u1-snake", "Zephyra-Snake_Multicolor_v1.1(1)_PLA_17h38m.gcode", 400, "Zephyra-Snake_Multicolor_v1.1(1)", 0, ""),
        rec("X1C", "x1c-own", "Dragon-Egg_120%(X1C)(1)_plate_2.gcode.3mf", 50, "Dragon-Egg_120%(X1C)(1)", 1, ""),
    };
    const std::map<std::string, std::string> jobs = {
        { "X1C", "Dragon-Egg_120_(X1C)(1)_plate_2.3mf" },   // its own (older) send: step 1 beats newer ones elsewhere
        { "H2D", "Dragon-Egg_120_(X1C)(1)_Bottom.3mf" },     // only the H2S has the Bottom plate: step 3
        { "H2C", "Zephyra-Snake_Multicolor_PETG_plate_2.3mf" }, // never sliced under that project here: none
        { "H2S", "Dragon_Egg_-_Seamless_+_Twist-Click" },    // step 1
        { "U1-B", "Zephyra-Snake_Multicolor_v1.1(1)_PLA_17h38m.gcode" }, // the same file on a second U1: step 3
        { "P1S", "Dragon-Egg_120_(X1C)(1)_plate_2.3mf" },   // no own record: the newest plate-2 record elsewhere
    };
    const std::map<std::string, std::string> got = pick_job_thumbnails(recs, jobs);
    CHECK(got.at("X1C") == "x1c-own");
    CHECK(got.at("H2D") == "h2s-bottom");
    CHECK(got.count("H2C") == 0);
    CHECK(got.at("H2S") == "h2s-bottom");
    CHECK(got.at("U1-B") == "u1-snake");
    CHECK(got.at("P1S") == "cc-plate2-new");

    // Step 2 on the same printer beats step 3: the X1C's own record found by project and plate.
    std::vector<ArchiveRecord> own = recs;
    own.back().sent_name = "renamed.gcode.3mf";
    own.back().file      = "x_renamed.gcode.3mf";
    CHECK(pick_job_thumbnails(own, jobs).at("X1C") == "x1c-own");
}

TEST_CASE("Job thumbnail: the URL version changes per job and per picture", "[HubJobThumbnail]")
{
    const std::string a = thumbnail_version("benchy", "r1");
    CHECK(a.size() == 12);
    CHECK(a == thumbnail_version("benchy", "r1")); // stable
    CHECK(a != thumbnail_version("benchy", "r3")); // same name, new send
    CHECK(a != thumbnail_version("cube", "r1"));
    CHECK(a.find_first_not_of("0123456789abcdef") == std::string::npos);
}

// ---- 2026-12-09: a U1 job uploaded with Upload (not Upload + Print), started later on the printer ----

TEST_CASE("Job thumbnail: an upload-only U1 send is archived when the pre-print dialog closes", "[HubJobThumbnail]")
{
    using Slic3r::GUI::GcodeArchive::mode_on_preprint_close;
    // The Upload page reached none of the other hooks: the dialog's success flag stores it.
    CHECK(mode_on_preprint_close(true, true, false) == "upload");
    // Upload + Print whose start hook was missed is still stored, as a print.
    CHECK(mode_on_preprint_close(false, true, false) == "print");
    // Already stored by an earlier hook of this send (the print start): never twice.
    CHECK(mode_on_preprint_close(true, true, true).empty());
    CHECK(mode_on_preprint_close(false, true, true).empty());
    // A cancelled or failed page stores nothing.
    CHECK(mode_on_preprint_close(true, false, false).empty());
    CHECK(mode_on_preprint_close(false, false, false).empty());
}

TEST_CASE("Job thumbnail: a U1 reports the uploaded name as it was sent, numeric prefix and all", "[HubJobThumbnail]")
{
    // The project's own "0123 " prefix is part of the name: the printer does not add or drop it.
    const std::vector<ArchiveRecord> recs = {
        { "sm:U1-A", "u1a", "0123 Sample Model MC_PLA_5h26m.gcode", "20261209-173807_U1_0123_Sample_Model_MC_PLA_5h26m.gcode", 100 },
        { "sm:U1-B", "u1b", "0456 - Sample (MC & AMS) BETA_PLA_6h13m.gcode",
          "20261209-201338_U2_0456_-_Sample__MC___AMS__BETA_PLA_6h13m.gcode", 200 },
    };
    const std::map<std::string, std::string> jobs = {
        { "sm:U1-A", "0123 Sample Model MC_PLA_5h26m.gcode" },
        { "sm:U1-B", "0456 - Sample (MC & AMS) BETA_PLA_6h13m.gcode" },
    };
    const std::map<std::string, std::string> got = pick_job_thumbnails(recs, jobs);
    CHECK(got.at("sm:U1-A") == "u1a");
    CHECK(got.at("sm:U1-B") == "u1b");
}

// ---- the printer's own picture when the archive has none (HubMoonrakerThumb) ----

namespace {
namespace MT = Slic3r::HubMoonrakerThumb;

std::string fake_png(size_t n)
{
    std::string s("\x89PNG\r\n\x1a\n", 8);
    s.resize(std::max<size_t>(n, 8), 'x');
    return s;
}

// A fake printer: url -> body, a missing url fails. Counts every request.
struct FakeHttp
{
    std::map<std::string, std::string> pages;
    std::vector<std::string>           asked;
    MT::Cache::HttpGet get()
    {
        return [this](const std::string& url, size_t max_bytes, std::string& body) {
            asked.push_back(url);
            auto it = pages.find(url);
            if (it == pages.end() || it->second.size() > max_bytes) return false;
            body = it->second;
            return true;
        };
    }
};

MT::Cache::Spawn run_now()
{
    return [](std::function<void()> fn) { fn(); };
}

const char* METADATA_BODY = R"({"result":{"size":2689632,"thumbnails":[
    {"width":96,"height":96,"size":5507,"relative_path":".thumbs/job-96x96.png"},
    {"width":32,"height":32,"size":1373,"relative_path":".thumbs/job-32x32.png"},
    {"width":300,"height":300,"size":9566,"relative_path":".thumbs/job-300x300.png"},
    {"width":48,"height":48,"size":1035,"relative_path":".thumbs/job-48x48.png"}]}})";
} // namespace

TEST_CASE("Printer thumbnail: Moonraker metadata parsing and the largest picture", "[HubJobThumbnail]")
{
    const std::vector<MT::Thumb> t = MT::parse_metadata(METADATA_BODY);
    REQUIRE(t.size() == 4);
    CHECK(t[2].width == 300);
    CHECK(t[2].size == 9566);
    CHECK(MT::largest(t) == ".thumbs/job-300x300.png");

    // The same area: the bigger file wins. No relative_path (a data: URL only): left out.
    CHECK(MT::largest(MT::parse_metadata(R"({"result":{"thumbnails":[
        {"width":64,"height":64,"size":10,"relative_path":"a.png"},
        {"width":64,"height":64,"size":20,"relative_path":"b.png"},
        {"width":900,"height":900,"url":"data:image/png;base64,AAAA"}]}})")) == "b.png");
    CHECK(MT::parse_metadata(R"({"result":{"size":1}})").empty());
    CHECK(MT::parse_metadata("not json").empty());
    CHECK(MT::largest({}).empty());
}

TEST_CASE("Printer thumbnail: the picture's path for jobs in sub-folders, encoded per segment", "[HubJobThumbnail]")
{
    CHECK(MT::thumbnail_path("cube.gcode", ".thumbs/cube-300x300.png") == "/server/files/gcodes/.thumbs/cube-300x300.png");
    CHECK(MT::thumbnail_path("parts/v2/cube.gcode", ".thumbs/cube-300x300.png") ==
          "/server/files/gcodes/parts/v2/.thumbs/cube-300x300.png");
    CHECK(MT::thumbnail_path("0456 - Sample (MC & AMS).gcode", ".thumbs/0456 - Sample (MC & AMS)-300x300.png") ==
          "/server/files/gcodes/.thumbs/0456%20-%20Sample%20%28MC%20%26%20AMS%29-300x300.png");
    CHECK(MT::metadata_path("parts/a b&c.gcode") == "/server/files/metadata?filename=parts%2Fa%20b%26c.gcode");
    // Never out of the gcodes root, never somewhere else.
    CHECK(MT::thumbnail_path("cube.gcode", "../../config/printer.cfg").empty());
    CHECK(MT::thumbnail_path("cube.gcode", "/etc/passwd").empty());
    CHECK(MT::thumbnail_path("cube.gcode", "http://elsewhere/x.png").empty());
    CHECK(MT::thumbnail_path("cube.gcode", "data:image/png;base64,AAAA").empty());
    CHECK(MT::thumbnail_path("cube.gcode", ".thumbs\\x.png").empty());
    CHECK(MT::thumbnail_path("../cube.gcode", ".thumbs/x.png").empty());
    CHECK(MT::thumbnail_path("", ".thumbs/x.png").empty());
    CHECK(MT::is_png(fake_png(20)));
    CHECK_FALSE(MT::is_png("<html>"));
}

TEST_CASE("Printer thumbnail: an archive record wins over the printer's own picture", "[HubJobThumbnail]")
{
    int  asked = 0;
    auto own   = [&]() { ++asked; return true; };
    const RowThumbnail a = pick_row_thumbnail("sm:U1-A", "cube.gcode", "rec-1", own);
    CHECK(a.version == thumbnail_version("cube.gcode", "rec-1"));
    CHECK_FALSE(a.own);
    CHECK(asked == 0); // no fetch is even started

    const RowThumbnail b = pick_row_thumbnail("sm:U1-A", "cube.gcode", "", own);
    CHECK(b.own);
    CHECK(asked == 1);
    CHECK(b.version == thumbnail_version("cube.gcode", "printer:sm:U1-A"));
    CHECK(b.version != a.version);
    // Not fetched yet: no field.
    CHECK(pick_row_thumbnail("sm:U1-A", "cube.gcode", "", [] { return false; }).version.empty());

    CHECK(wants_own_thumbnail("snapmaker", "sm:U1-A", true, true, false, "cube.gcode"));
    CHECK_FALSE(wants_own_thumbnail("snapmaker", "sm:U1-A", true, false, false, "cube.gcode")); // idle
    CHECK_FALSE(wants_own_thumbnail("snapmaker", "sm:U1-A", false, true, false, "cube.gcode")); // offline
    CHECK_FALSE(wants_own_thumbnail("snapmaker", "sm:U1-A", true, true, true, "cube.gcode"));   // stale
    CHECK_FALSE(wants_own_thumbnail("snapmaker", "connect", true, true, false, "cube.gcode"));  // the cloud broker
    CHECK_FALSE(wants_own_thumbnail("bambu", "SERIAL", true, true, false, "cube.gcode"));
    CHECK_FALSE(wants_own_thumbnail("snapmaker", "sm:U1-A", true, true, false, ""));
}

TEST_CASE("Printer thumbnail: fetched once per job, a new job fetches again", "[HubJobThumbnail]")
{
    const std::string base = "http://printer.test";
    FakeHttp          http;
    http.pages[base + MT::metadata_path("a.gcode")] = METADATA_BODY;
    http.pages[base + "/server/files/gcodes/.thumbs/job-300x300.png"] = fake_png(100);
    http.pages[base + MT::metadata_path("sub/b.gcode")] =
        R"({"result":{"thumbnails":[{"width":300,"height":300,"size":9,"relative_path":".thumbs/b-300x300.png"}]}})";
    http.pages[base + "/server/files/gcodes/sub/.thumbs/b-300x300.png"] = fake_png(200);

    MT::Cache cache(http.get(), run_now());
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 1000).size() == 100);
    CHECK(cache.fetches_started() == 1);
    CHECK(http.asked.size() == 2);
    // Again, and from the route: the cached picture, nothing asked.
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 2000).size() == 100);
    CHECK(cache.peek("sm:U1-A", "a.gcode").size() == 100);
    CHECK(cache.fetches_started() == 1);
    CHECK(http.asked.size() == 2);

    // The printer moved on: the old picture is gone and the new job's is fetched.
    CHECK(cache.get("sm:U1-A", base, "sub/b.gcode", 3000).size() == 200);
    CHECK(cache.fetches_started() == 2);
    CHECK(cache.peek("sm:U1-A", "a.gcode").empty());
    CHECK(cache.entries() == 1);
}

TEST_CASE("Printer thumbnail: a failed fetch backs off, a file with no picture is not asked again soon", "[HubJobThumbnail]")
{
    const std::string base = "http://printer.test";
    FakeHttp          http; // nothing answers
    MT::Cache::Limits lim;
    lim.first_backoff_ms = 1000;
    lim.max_backoff_ms   = 4000;
    lim.none_retry_ms    = 60000;
    MT::Cache cache(http.get(), run_now(), lim);

    CHECK(cache.get("sm:U1-A", base, "a.gcode", 0).empty());
    CHECK(cache.fetches_started() == 1);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 999).empty()); // inside the backoff: nothing asked
    CHECK(cache.fetches_started() == 1);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 1000).empty()); // over: second try fails, backoff 2 s
    CHECK(cache.fetches_started() == 2);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 2999).empty());
    CHECK(cache.fetches_started() == 2);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 3000).empty()); // third: backoff 4 s (the cap)
    CHECK(cache.fetches_started() == 3);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 7000).empty()); // fourth: still 4 s
    CHECK(cache.fetches_started() == 4);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 10999).empty());
    CHECK(cache.fetches_started() == 4);

    // The printer comes back: the next try after the backoff succeeds.
    http.pages[base + MT::metadata_path("a.gcode")] = METADATA_BODY;
    http.pages[base + "/server/files/gcodes/.thumbs/job-300x300.png"] = fake_png(50);
    CHECK(cache.get("sm:U1-A", base, "a.gcode", 11000).size() == 50);

    // A file the printer has no picture for: one metadata answer, then quiet until none_retry_ms.
    http.pages[base + MT::metadata_path("plain.gcode")] = R"({"result":{"size":5,"thumbnails":[]}})";
    CHECK(cache.get("sm:U1-B", base, "plain.gcode", 0).empty());
    CHECK(cache.fetches_started() == 6);
    CHECK(cache.get("sm:U1-B", base, "plain.gcode", 59999).empty());
    CHECK(cache.fetches_started() == 6);

    // Not a PNG (an error page served 200): a failure, not a picture.
    http.pages[base + MT::metadata_path("html.gcode")] = METADATA_BODY;
    http.pages[base + "/server/files/gcodes/.thumbs/job-300x300.png"] = "<html>oops</html>";
    CHECK(cache.get("sm:U1-C", base, "html.gcode", 0).empty());
}

TEST_CASE("Printer thumbnail: the cache is size-capped, least recently used goes first", "[HubJobThumbnail]")
{
    const std::string base = "http://printer.test";
    FakeHttp          http;
    for (const char* j : { "a.gcode", "b.gcode", "c.gcode" }) http.pages[base + MT::metadata_path(j)] = METADATA_BODY;
    http.pages[base + "/server/files/gcodes/.thumbs/job-300x300.png"] = fake_png(400);
    MT::Cache::Limits lim;
    lim.max_bytes = 1000; // two pictures fit, three do not
    MT::Cache cache(http.get(), run_now(), lim);

    CHECK(cache.get("p1", base, "a.gcode", 1).size() == 400);
    CHECK(cache.get("p2", base, "b.gcode", 2).size() == 400);
    CHECK(cache.get("p1", base, "a.gcode", 3).size() == 400); // p1 used again: p2 is now the oldest
    CHECK(cache.get("p3", base, "c.gcode", 4).size() == 400);
    CHECK(cache.bytes() <= 1000);
    CHECK(cache.peek("p2", "b.gcode").empty());
    CHECK(cache.peek("p1", "a.gcode").size() == 400);
    CHECK(cache.peek("p3", "c.gcode").size() == 400);

    // One picture over the per-image cap is refused.
    MT::Cache::Limits small;
    small.max_image = 100;
    MT::Cache tiny(http.get(), run_now(), small);
    CHECK(tiny.get("p1", base, "a.gcode", 1).empty());
}

TEST_CASE("Printer thumbnail: a fetch that lands after the job changed is dropped", "[HubJobThumbnail]")
{
    const std::string base = "http://printer.test";
    FakeHttp          http;
    http.pages[base + MT::metadata_path("a.gcode")] = METADATA_BODY;
    http.pages[base + "/server/files/gcodes/.thumbs/job-300x300.png"] = fake_png(30);
    std::vector<std::function<void()>> queued; // a background thread that has not run yet
    MT::Cache cache(http.get(), [&](std::function<void()> fn) { queued.push_back(std::move(fn)); });

    CHECK(cache.get("p1", base, "a.gcode", 0).empty()); // pending
    CHECK(cache.get("p1", base, "a.gcode", 1).empty()); // still pending: no second fetch
    CHECK(queued.size() == 1);
    CHECK(cache.get("p1", base, "b.gcode", 2).empty()); // the job changed before it landed
    REQUIRE(queued.size() == 2);
    queued[0](); // a.gcode's fetch lands late
    CHECK(cache.peek("p1", "a.gcode").empty());
    CHECK(cache.peek("p1", "b.gcode").empty()); // b's own fetch has not run
}
