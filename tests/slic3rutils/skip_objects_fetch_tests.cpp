// Skip objects P2: Bambu prints EdgeSlicer did not send, their file fetched from the printer's storage
// (SkipObjectsFetch.hpp). No network: the fetch is a stub, or the real one against a pretend printer
// behind the BambuSource API (as printer_timelapse_tests.cpp drives the tunnel).

#include <catch2/catch.hpp>

#include "slic3r/GUI/PrinterTimelapse.hpp"
#include "slic3r/GUI/SkipObjects.hpp"
#include "slic3r/GUI/SkipObjectsFetch.hpp"

#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using nlohmann::json;
namespace SO  = Slic3r::GUI::SkipObjects;
namespace SB  = Slic3r::GUI::SkipObjects::Bambu;
namespace TL  = Slic3r::GUI::Timelapse;
namespace bfs = boost::filesystem;

namespace {

const char* SLICE_INFO_1 = R"(<?xml version="1.0" encoding="UTF-8"?>
<config>
  <plate>
    <metadata key="index" value="1"/>
    <metadata key="label_object_enabled" value="true"/>
    <object identify_id="75" name="Cube" skipped="false" />
    <object identify_id="76" name="Cube" skipped="false" />
    <object identify_id="120" name="Benchy" skipped="false" />
  </plate>
</config>
)";

const char* SLICE_INFO_LABELS_OFF = R"(<?xml version="1.0" encoding="UTF-8"?>
<config>
  <plate>
    <metadata key="index" value="1"/>
    <metadata key="label_object_enabled" value="false"/>
    <object identify_id="75" name="Cube" skipped="false" />
  </plate>
</config>
)";

const char* SLICE_INFO_TWO_PLATES = R"(<?xml version="1.0" encoding="UTF-8"?>
<config>
  <plate>
    <metadata key="index" value="1"/>
    <metadata key="label_object_enabled" value="true"/>
    <object identify_id="75" name="Cube" skipped="false" />
  </plate>
  <plate>
    <metadata key="index" value="2"/>
    <metadata key="label_object_enabled" value="true"/>
    <object identify_id="80" name="Ring" skipped="false" />
  </plate>
</config>
)";

const char* PROJECT_SETTINGS = R"({"printable_area": ["0x0", "256x0", "256x256", "0x256"]})";

const char* GCODE = R"(G90
M83
; start printing object, unique label id: 75
G1 X90 Y90
G1 X110 Y90 E1
G1 X110 Y110 E1
G1 X90 Y110 E1
; stop printing object, unique label id: 75
; start printing object, unique label id: 76
G1 X130 Y90
G1 X150 Y90 E1
G1 X150 Y110 E1
G1 X130 Y110 E1
; stop printing object, unique label id: 76
; start printing object, unique label id: 120
G1 X120 Y150
G1 X140 Y150 E1
G1 X130 Y170 E1
; stop printing object, unique label id: 120
)";

// A G-code that labels an object slice_info doesn't have (another print of the same name).
const char* GCODE_OTHER = R"(G90
M83
; start printing object, unique label id: 999
G1 X10 Y10
G1 X20 Y10 E1
G1 X20 Y20 E1
; stop printing object, unique label id: 999
)";

// Plate 2's G-code of SLICE_INFO_TWO_PLATES.
const char* GCODE_RING = R"(G90
M83
; start printing object, unique label id: 80
G1 X10 Y10
G1 X20 Y10 E1
G1 X20 Y20 E1
; stop printing object, unique label id: 80
)";

// A temp folder of the test's own; removed when the test ends.
struct TempDir
{
    bfs::path dir;
    TempDir()
    {
        dir = bfs::temp_directory_path() / bfs::unique_path("skipfetch-test-%%%%-%%%%");
        bfs::create_directories(dir);
    }
    ~TempDir()
    {
        boost::system::error_code ec;
        bfs::remove_all(dir, ec);
    }
    std::string str() const { return dir.string(); }
    size_t      files() const
    {
        size_t n = 0;
        for (bfs::recursive_directory_iterator it(dir), end; it != end; ++it)
            if (bfs::is_regular_file(it->path())) ++n;
        return n;
    }
};

// A made-up sliced job as bytes (a .gcode.3mf).
std::string job_bytes(const std::string& slice_info = SLICE_INFO_1, const std::string& gcode = GCODE, int plate = 1)
{
    TempDir        t;
    const bfs::path path = t.dir / "job.gcode.3mf";
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    REQUIRE(Slic3r::open_zip_writer(&zip, path.string()));
    auto add = [&zip](const std::string& name, const std::string& text) {
        REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_DEFAULT_COMPRESSION));
    };
    add("Metadata/slice_info.config", slice_info);
    add("Metadata/project_settings.config", PROJECT_SETTINGS);
    add("Metadata/plate_" + std::to_string(plate) + ".gcode", gcode);
    REQUIRE(mz_zip_writer_finalize_archive(&zip));
    REQUIRE(Slic3r::close_zip_writer(&zip));
    boost::nowide::ifstream in(path.string(), std::ios::binary);
    std::stringstream       ss;
    ss << in.rdbuf();
    return ss.str();
}

void write_bytes(const std::string& path, const std::string& bytes)
{
    boost::nowide::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), (std::streamsize) bytes.size());
}

// An H2D printing a job started from its own screen: online, Part Skip in its "fun", nothing skipped.
SB::Push printing_h2d(std::vector<int> skipped = {})
{
    SB::Push p;
    p.dev_id       = "0948AB000000000";
    p.name         = "H2D";
    p.found        = true;
    p.online       = true;
    p.connected    = true;
    p.supported    = true;
    p.print_status = "RUNNING";
    p.subtask_name = "Benchy job";
    p.gcode_file   = "/data/Metadata/plate_1.gcode";
    p.plate        = 1;
    p.skipped      = std::move(skipped);
    return p;
}

SB::StorageFile sfile(const std::string& name, const std::string& path, long long time, std::uint64_t size = 1000)
{
    SB::StorageFile f;
    f.name = name;
    f.path = path;
    f.time = time;
    f.size = size;
    return f;
}

// A stub fetch: what it answers, how often it ran, and (when held) a gate it waits at.
struct Stub
{
    std::mutex              m;
    std::condition_variable cv;
    bool                    held { false };
    std::atomic<int>        calls { 0 };
    SB::FetchKind           kind { SB::FetchKind::Ok };
    std::string             bytes;
    std::string             file_name { "Benchy job.gcode.3mf" };
    SB::FetchLimits         seen;

    void release()
    {
        std::lock_guard<std::mutex> l(m);
        held = false;
        cv.notify_all();
    }
    SB::FetchFn fn()
    {
        return [this](const SB::Push&, const std::string& dest, const SB::FetchLimits& limits) {
            ++calls;
            {
                std::unique_lock<std::mutex> l(m);
                seen = limits;
                cv.wait(l, [this]() { return !held; });
            }
            SB::FetchResult r;
            r.kind = kind;
            if (kind == SB::FetchKind::Ok) {
                write_bytes(dest, bytes);
                r.file_name = file_name;
            }
            return r;
        };
    }
};

SB::Fetcher::Options options(const TempDir& index, const TempDir& temp, std::function<long long()> clock = nullptr)
{
    SB::Fetcher::Options o;
    o.index_root = index.str();
    o.temp_dir   = temp.str();
    o.now_ms     = std::move(clock);
    return o;
}

const std::chrono::seconds LONG_WAIT(20);

} // namespace

// ---- the file on the printer ------------------------------------------------------------------------------

TEST_CASE("Skip objects, fetch: the model list keeps the 3MF files that have a path", "[SkipObjects]")
{
    const json reply = json::parse(R"({"file_lists": [
        {"name": "Benchy job.gcode.3mf", "path": "/Benchy job.gcode.3mf", "time": 1765000000, "size": 2048},
        {"name": "old.3MF", "path": "/cache/old.3MF", "time": 1764000000, "size": "12"},
        {"name": "video.mp4", "path": "/timelapse/video.mp4", "size": 10},
        {"name": "plain.gcode", "path": "/plain.gcode"},
        {"name": "nopath.3mf"}
    ]})");
    const std::vector<SB::StorageFile> files = SB::parse_model_list(reply, "internal");
    REQUIRE(files.size() == 2);
    CHECK(files[0].name == "Benchy job.gcode.3mf");
    CHECK(files[0].path == "/Benchy job.gcode.3mf");
    CHECK(files[0].size == 2048);
    CHECK(files[0].time == 1765000000);
    CHECK(files[0].storage == "internal");
    CHECK(files[1].name == "old.3MF");
    CHECK(SB::parse_model_list(json::object(), "").empty());
    CHECK(SB::parse_model_list(json::parse(R"({"file_lists": 3})"), "").empty());
}

TEST_CASE("Skip objects, fetch: the file is chosen from the push fields", "[SkipObjects]")
{
    SB::Push p = printing_h2d();
    SECTION("by subtask_name when gcode_file only names the plate's G-code: the newest of that name")
    {
        const std::vector<SB::StorageFile> files = { sfile("Other.gcode.3mf", "/Other.gcode.3mf", 300),
                                                     sfile("Benchy job.gcode.3mf", "/Benchy job.gcode.3mf", 100),
                                                     sfile("benchy JOB.3mf", "/cache/benchy JOB.3mf", 200) };
        CHECK(SB::choose_file(p, files) == 2);
    }
    SECTION("the path the printer names wins over a newer file of the same name")
    {
        p.subtask_name = "Benchy job";
        p.gcode_file   = "/sdcard/Benchy job.gcode.3mf";
        const std::vector<SB::StorageFile> files = { sfile("Benchy job.gcode.3mf", "/cache/Benchy job.gcode.3mf", 900),
                                                     sfile("Benchy job.gcode.3mf", "/sdcard/Benchy job.gcode.3mf", 100) };
        CHECK(SB::choose_file(p, files) == 1);
    }
    SECTION("by gcode_file when there is no subtask_name")
    {
        p.subtask_name = "";
        p.gcode_file   = "Benchy job.gcode.3mf";
        CHECK(SB::choose_file(p, { sfile("Benchy job.gcode.3mf", "/x/Benchy job.gcode.3mf", 1) }) == 0);
    }
    SECTION("no file of the job's name, or no name at all: none")
    {
        CHECK(SB::choose_file(p, { sfile("Other.gcode.3mf", "/Other.gcode.3mf", 1) }) == -1);
        CHECK(SB::choose_file(p, {}) == -1);
        p.subtask_name = "";
        CHECK(SB::choose_file(p, { sfile("plate_1.gcode.3mf", "/plate_1.gcode.3mf", 1) }) == -1);
        CHECK_FALSE(SB::has_job_name(p));
    }
}

// ---- the fetched file must be the print that is running --------------------------------------------------

TEST_CASE("Skip objects, fetch: the fetched file is checked against the running print", "[SkipObjects]")
{
    TempDir           t;
    const std::string path = (t.dir / "fetched.gcode.3mf").string();
    SB::Job           job;
    SECTION("the plate, the objects and their footprints")
    {
        write_bytes(path, job_bytes());
        REQUIRE_FALSE(SB::fetched_job(path, printing_h2d({ 76 }), job).refused());
        CHECK(job.plate == 1);
        CHECK(job.label_objects);
        REQUIRE(job.objects.size() == 3);
        CHECK(job.has_footprints);
        CHECK(job.footprints.size() == 3);
    }
    SECTION("an id the printer reports skipped that the plate doesn't have: job_mismatch")
    {
        write_bytes(path, job_bytes());
        const SO::Refusal r = SB::fetched_job(path, printing_h2d({ 76, 500 }), job);
        CHECK(r.status == 409);
        CHECK(r.code == "job_mismatch");
        CHECK(r.message == SB::FetchMsg::MISMATCH);
    }
    SECTION("the G-code labels an object slice_info doesn't list: job_mismatch")
    {
        write_bytes(path, job_bytes(SLICE_INFO_1, GCODE_OTHER));
        CHECK(SB::fetched_job(path, printing_h2d(), job).code == "job_mismatch");
    }
    SECTION("the printer runs plate 2 of a one-plate file: job_mismatch")
    {
        write_bytes(path, job_bytes());
        SB::Push p = printing_h2d();
        p.plate    = 2;
        CHECK(SB::fetched_job(path, p, job).code == "job_mismatch");
    }
    SECTION("two plates and the printer doesn't say which: job_mismatch; when it does, that plate")
    {
        write_bytes(path, job_bytes(SLICE_INFO_TWO_PLATES, GCODE_RING, 2));
        SB::Push p = printing_h2d();
        p.plate    = -1;
        CHECK(SB::fetched_job(path, p, job).code == "job_mismatch");
        p.plate = 2;
        REQUIRE_FALSE(SB::fetched_job(path, p, job).refused());
        REQUIRE(job.objects.size() == 1);
        CHECK(job.objects[0].identify_id == 80);
    }
    SECTION("not a sliced job: fetch_failed, unreadable")
    {
        write_bytes(path, "not a zip");
        const SO::Refusal r = SB::fetched_job(path, printing_h2d(), job);
        CHECK(r.code == "fetch_failed");
        CHECK(r.message == SB::FetchMsg::UNREADABLE);
    }
    SECTION("labels off is no refusal here: the job says so, and refusal() answers labels_off")
    {
        write_bytes(path, job_bytes(SLICE_INFO_LABELS_OFF, "G1 X1 Y1\n"));
        REQUIRE_FALSE(SB::fetched_job(path, printing_h2d(), job).refused());
        CHECK_FALSE(job.label_objects);
        CHECK(SB::refusal(printing_h2d(), &job).code == "labels_off");
    }
}

// ---- the coordinator ----------------------------------------------------------------------------------

TEST_CASE("Skip objects, fetch: one fetch per printer, its result shared", "[SkipObjects]")
{
    TempDir index, temp;
    Stub    stub;
    stub.bytes = job_bytes();
    stub.held  = true;
    SB::Fetcher f(stub.fn(), options(index, temp));
    const SB::Push p = printing_h2d();

    auto a = f.job(p);
    auto b = f.job(p);
    // A second print on the same printer waits for the first fetch to end.
    SB::Push other     = p;
    other.subtask_name = "Other job";
    auto     c         = f.job(other);
    for (const auto& j : { a, b, c }) {
        REQUIRE(j);
        CHECK(j->unavailable.code == "fetching");
        CHECK(j->unavailable.status == 409);
        CHECK(j->unavailable.message == SB::FetchMsg::FETCHING);
    }
    // Callers waiting on it in other threads share its result.
    std::shared_ptr<const SB::Job> waited;
    std::thread                    waiter([&]() { waited = f.job(p, std::chrono::milliseconds(15000)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(f.started() == 1);
    CHECK(f.running() == 1);
    stub.release();
    waiter.join();
    REQUIRE(f.wait_idle(LONG_WAIT));
    CHECK(stub.calls == 1);
    REQUIRE(waited);
    CHECK_FALSE(waited->unavailable.refused());
    CHECK(waited->objects.size() == 3);
    auto d = f.job(p);
    CHECK(d.get() == waited.get()); // the same result, no second fetch
    CHECK(f.started() == 1);
    // The limits the fetch was given: the size cap and a deadline.
    CHECK(stub.seen.max_bytes == SB::FETCH_MAX_BYTES);
    CHECK(stub.seen.deadline_ms > 0);
    CHECK(temp.files() == 0); // the temp copy is gone
}

TEST_CASE("Skip objects, fetch: a failure is kept for a few minutes, a busy printer for less", "[SkipObjects]")
{
    TempDir                 index, temp;
    Stub                    stub;
    std::atomic<long long>  clock { 1000000 };
    SB::Fetcher             f(stub.fn(), options(index, temp, [&clock]() { return clock.load(); }));
    const SB::Push          p = printing_h2d();

    SECTION("not on the printer's storage")
    {
        stub.kind = SB::FetchKind::NoFile;
        auto j    = f.job(p, std::chrono::milliseconds(15000));
        REQUIRE(f.wait_idle(LONG_WAIT));
        j = f.job(p);
        CHECK(j->unavailable.code == "fetch_failed");
        CHECK(j->unavailable.message == SB::FetchMsg::NOT_ON_STORAGE);
        // A phone polling every few seconds doesn't make the PC ask again...
        for (int i = 0; i < 10; ++i) {
            clock += 3000;
            CHECK(f.job(p)->unavailable.code == "fetch_failed");
        }
        CHECK(stub.calls == 1);
        // ...until the failure is FETCH_FAILURE_TTL_S old.
        clock += (long long) SB::FETCH_FAILURE_TTL_S * 1000;
        CHECK(f.job(p)->unavailable.code == "fetching");
        REQUIRE(f.wait_idle(LONG_WAIT));
        CHECK(stub.calls == 2);
    }
    SECTION("busy: asked again after FETCH_BUSY_TTL_S")
    {
        stub.kind = SB::FetchKind::Busy;
        f.job(p);
        REQUIRE(f.wait_idle(LONG_WAIT));
        CHECK(f.job(p)->unavailable.message == SB::FetchMsg::BUSY);
        clock += (long long) SB::FETCH_BUSY_TTL_S * 1000 - 1;
        CHECK(f.job(p)->unavailable.message == SB::FetchMsg::BUSY);
        clock += 2;
        f.job(p);
        REQUIRE(f.wait_idle(LONG_WAIT));
        CHECK(stub.calls == 2);
    }
    SECTION("a mismatch is kept as one too")
    {
        stub.bytes = job_bytes();
        const SB::Push skipped_other = printing_h2d({ 500 });
        f.job(skipped_other);
        REQUIRE(f.wait_idle(LONG_WAIT));
        CHECK(f.job(skipped_other)->unavailable.code == "job_mismatch");
        CHECK(stub.calls == 1);
        CHECK(index.files() == 0); // nothing indexed
    }
    SECTION("a job with no name to look for: the printer isn't asked")
    {
        SB::Push nameless     = p;
        nameless.subtask_name = "";
        f.job(nameless);
        REQUIRE(f.wait_idle(LONG_WAIT));
        CHECK(f.job(nameless)->unavailable.message == SB::FetchMsg::NOT_ON_STORAGE);
        CHECK(stub.calls == 0);
    }
}

TEST_CASE("Skip objects, fetch: every outcome has its reason", "[SkipObjects]")
{
    using K = SB::FetchKind;
    CHECK_FALSE(SB::fetch_refusal(K::Ok).refused());
    CHECK(SB::fetch_refusal(K::NoFile).code == "fetch_failed");
    CHECK(SB::fetch_refusal(K::TooBig).message == SB::FetchMsg::TOO_BIG);
    // A cloud-only printer: no LAN address or access code. It keeps not_from_edgeslicer, saying why.
    CHECK(SB::fetch_refusal(K::NoLan).code == "not_from_edgeslicer");
    CHECK(SB::fetch_refusal(K::NoLan).message == SB::FetchMsg::NEEDS_LAN);
    CHECK(SB::fetch_refusal(K::NoTunnel).code == "not_from_edgeslicer");
    CHECK(SB::fetch_refusal(K::NoBrowsing).code == "not_from_edgeslicer");
    CHECK(SB::fetch_refusal(K::NotConnected).code == "offline");
    CHECK(SB::fetch_refusal(K::Timeout).status == 504);
    CHECK(SB::fetch_refusal(K::Failed).status == 502);
    for (K k : { K::NoFile, K::TooBig, K::NoLan, K::NoTunnel, K::NoBrowsing, K::NotConnected, K::Busy, K::Timeout, K::Failed })
        CHECK_FALSE(SB::fetch_refusal(k).message.empty());
}

TEST_CASE("Skip objects, fetch: the index entry is written from the fetched file", "[SkipObjects]")
{
    TempDir index, temp;
    Stub    stub;
    stub.bytes = job_bytes();
    SB::Fetcher    f(stub.fn(), options(index, temp));
    const SB::Push p = printing_h2d({ 76 });
    auto           j = f.job(p, std::chrono::milliseconds(15000));
    REQUIRE(f.wait_idle(LONG_WAIT));
    j = f.job(p);
    REQUIRE_FALSE(j->unavailable.refused());

    const std::vector<SB::IndexEntry> got = SB::read_index(index.str(), p.dev_id);
    REQUIRE(got.size() == 1);
    const SB::IndexEntry& e = got[0];
    CHECK(e.fetched);
    CHECK(e.sent_name == "Benchy job.gcode.3mf");
    CHECK(e.file == "Benchy job.gcode.3mf");
    CHECK(e.plate == 1);
    REQUIRE(e.job.objects.size() == 3);
    CHECK(e.job.objects[0].name == "Cube");
    CHECK(e.job.objects[1].name == "Cube (2)");
    CHECK(e.job.footprints.size() == 3);
    // A later read (after a restart: no fetcher memory) answers from the index, as for a send.
    const SB::JobLookup found = SB::lookup_job(p, index.str(), nullptr);
    CHECK(found.source == SB::JobLookup::Source::Index);
    // And the answers are the ones a send gets.
    const json row = SB::row_json(p, j.get());
    CHECK(row["available"] == true);
    CHECK(row["total"] == 3);
    CHECK(row["skipped"] == 1);
}

TEST_CASE("Skip objects, fetch: labels off is still labels_off once the file shows it", "[SkipObjects]")
{
    TempDir index, temp;
    Stub    stub;
    stub.bytes = job_bytes(SLICE_INFO_LABELS_OFF, "G1 X1 Y1\n");
    SB::Fetcher    f(stub.fn(), options(index, temp));
    const SB::Push p = printing_h2d();
    f.job(p);
    REQUIRE(f.wait_idle(LONG_WAIT));
    auto       j   = f.job(p);
    const json row = SB::row_json(p, j.get());
    CHECK(row["available"] == false);
    CHECK(row["reason"] == "labels_off");
    CHECK(row["message"] == SO::Msg::LABELS_OFF);
}

TEST_CASE("Skip objects, fetch: the fetching reason in /objects, the row and a skip", "[SkipObjects]")
{
    TempDir index, temp;
    Stub    stub;
    stub.bytes = job_bytes();
    stub.held  = true;
    SB::Fetcher    f(stub.fn(), options(index, temp));
    const SB::Push p   = printing_h2d();
    SB::JobFn      fn  = [&f](const SB::Push& push, bool) { return f.job(push); };
    const json     who = json{ { "id", p.dev_id }, { "name", p.name }, { "kind", "bambu" } };

    const SB::ObjectsAnswer o = SB::objects_call(who, p, fn);
    CHECK(o.status == 409);
    CHECK(o.body["error"] == "fetching");
    CHECK(o.body["code"] == 409);
    CHECK(o.body["message"] == SB::FetchMsg::FETCHING);

    const json row = SB::row_call(p, fn);
    CHECK(row["available"] == false);
    CHECK(row["reason"] == "fetching");
    CHECK(row["message"] == SB::FetchMsg::FETCHING);

    std::vector<int> out;
    const SO::Refusal r = SB::skip_call({ "75" }, p, fn, out);
    CHECK(r.code == "fetching");
    CHECK(out.empty());

    stub.release();
    REQUIRE(f.wait_idle(LONG_WAIT));
    const SB::ObjectsAnswer done = SB::objects_call(who, p, fn);
    CHECK(done.status == 200);
    CHECK(done.body["objects"].size() == 3);
    CHECK(SB::row_call(p, fn)["available"] == true);
    CHECK_FALSE(SB::skip_call({ "75" }, p, fn, out).refused());
    CHECK(out == std::vector<int>{ 75 });
    CHECK(stub.calls == 1);
}

// ---- the real fetch against a pretend printer -----------------------------------------------------------

namespace {

struct FakePrinter
{
    std::map<std::string, std::map<std::string, std::string>> storages; // storage -> path -> bytes
    std::map<std::string, std::uint64_t>                      listed_size; // path -> size the list claims
    int                                                       open_result { 0 };
    size_t                                                    chunk { 1000 };
    std::deque<std::string>                                   out;
    std::string                                               current;
    std::vector<json>                                         requests;
};
FakePrinter* g_printer = nullptr;

std::string sample_of(int result, int seq, const json& reply, const std::string& payload = std::string())
{
    json root;
    root["result"]   = result;
    root["sequence"] = seq;
    root["reply"]    = reply;
    return root.dump() + "\n\n" + payload;
}

int  p_create(Bambu_Tunnel* t, char const* url)
{
    *t = (Bambu_Tunnel) g_printer;
    return std::strncmp(url, "bambu:///local/", 15) == 0 ? 0 : -1;
}
int  p_open(Bambu_Tunnel) { return 0; }
int  p_start(Bambu_Tunnel, int type) { return type == TL::CTRL_TYPE ? g_printer->open_result : -1; }
void p_close(Bambu_Tunnel) {}
void p_destroy(Bambu_Tunnel) {}

int p_send(Bambu_Tunnel, int ctrl, char const* data, int len)
{
    if (ctrl != TL::CTRL_TYPE) return -1;
    FakePrinter& p    = *g_printer;
    const json   root = json::parse(std::string(data, len));
    p.requests.push_back(root);
    const int   cmd = root["cmdtype"], seq = root["sequence"];
    const json& req = root["req"];
    if (cmd == TL::LIST_INFO) {
        const std::string storage = req.value("storage", "");
        auto              it      = p.storages.find(storage);
        if (req.value("type", "") != "model") { p.out.push_back(sample_of(TL::FILE_TYPE_ERR, seq, json::object())); return 0; }
        if (it == p.storages.end()) { p.out.push_back(sample_of(TL::STORAGE_UNAVAILABLE, seq, json::object())); return 0; }
        json lists = json::array();
        for (const auto& kv : it->second) {
            const std::string name = kv.first.substr(kv.first.find_last_of('/') + 1);
            const auto        ls   = p.listed_size.find(kv.first);
            lists.push_back(json{ { "name", name }, { "path", kv.first }, { "time", 1765000000 + (int) lists.size() },
                                  { "size", ls != p.listed_size.end() ? ls->second : kv.second.size() } });
        }
        p.out.push_back(sample_of(0, seq, json{ { "file_lists", lists } }));
    } else if (cmd == TL::FILE_DOWNLOAD) {
        const std::string path = req.value("path", "");
        const std::string* bytes = nullptr;
        for (const auto& s : p.storages) {
            auto f = s.second.find(path);
            if (f != s.second.end()) bytes = &f->second;
        }
        if (!bytes) { p.out.push_back(sample_of(TL::FILE_NO_EXIST, seq, json::object())); return 0; }
        TL::Md5 md5;
        md5.update(bytes->data(), bytes->size());
        const std::string digest = md5.hex();
        for (size_t off = 0;; off += p.chunk) {
            const std::string part = bytes->substr(off, p.chunk);
            const bool        last = off + p.chunk >= bytes->size();
            json              r{ { "offset", off }, { "total", bytes->size() }, { "size", part.size() } };
            if (last) r["file_md5"] = digest;
            p.out.push_back(sample_of(last ? 0 : 1, seq, r, part));
            if (last) break;
        }
    } else {
        p.out.push_back(sample_of(TL::ERROR_JSON, seq, json::object()));
    }
    return 0;
}

int p_read(Bambu_Tunnel, Bambu_Sample* s)
{
    FakePrinter& p = *g_printer;
    if (p.out.empty()) return Bambu_would_block;
    p.current = p.out.front();
    p.out.pop_front();
    s->buffer = (const unsigned char*) p.current.data();
    s->size   = (int) p.current.size();
    return 0;
}

BambuLib pretend_lib()
{
    BambuLib lib;
    std::memset(&lib, 0, sizeof(lib));
    lib.Bambu_Create        = p_create;
    lib.Bambu_Open          = p_open;
    lib.Bambu_StartStreamEx = p_start;
    lib.Bambu_SendMessage   = p_send;
    lib.Bambu_ReadSample    = p_read;
    lib.Bambu_Close         = p_close;
    lib.Bambu_Destroy       = p_destroy;
    return lib;
}

struct PrinterScope
{
    FakePrinter p;
    PrinterScope() { g_printer = &p; }
    ~PrinterScope() { g_printer = nullptr; }
};

SB::FetchLimits limits(std::uint64_t max = SB::FETCH_MAX_BYTES, long long deadline_in_ms = 60000)
{
    SB::FetchLimits l;
    l.max_bytes = max;
    l.now_ms    = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    l.deadline_ms = l.now_ms() + deadline_in_ms;
    return l;
}

const char* PRETEND_URL = "bambu:///local/192.0.2.20.?port=6000&user=bblp&passwd=x&device=TEST";

std::string read_bytes(const std::string& path)
{
    boost::nowide::ifstream in(path, std::ios::binary);
    std::stringstream       ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("Skip objects, fetch: the tunnel lists the model files and downloads the job's, read-only", "[SkipObjects]")
{
    PrinterScope   printer;
    const BambuLib lib   = pretend_lib();
    const std::string job = job_bytes();
    printer.p.storages["internal"]["/model/Other.gcode.3mf"]      = "x";
    printer.p.storages["internal"]["/model/Benchy job.gcode.3mf"] = job;
    TempDir           t;
    const std::string dest = (t.dir / "dest.3mf").string();
    SB::TunnelTarget  target{ PRETEND_URL, { "", "internal" } };

    SECTION("found on the internal storage (no SD card): the bytes arrive whole")
    {
        const SB::FetchResult r = SB::tunnel_fetch(lib, target, printing_h2d(), dest, limits());
        CHECK(r.kind == SB::FetchKind::Ok);
        CHECK(r.file_name == "Benchy job.gcode.3mf");
        CHECK(read_bytes(dest) == job);
        // Only LIST_INFO (type model, each storage) and FILE_DOWNLOAD: nothing that writes, renames or deletes.
        std::set<int> commands;
        for (const json& q : printer.p.requests) commands.insert(q["cmdtype"].get<int>());
        CHECK(commands == std::set<int>{ TL::LIST_INFO, TL::FILE_DOWNLOAD });
        REQUIRE(printer.p.requests.size() == 3);
        CHECK(printer.p.requests[0]["req"]["type"] == "model");
        CHECK_FALSE(printer.p.requests[0]["req"].contains("storage"));
        CHECK(printer.p.requests[1]["req"]["storage"] == "internal");
        CHECK(printer.p.requests[2]["req"]["path"] == "/model/Benchy job.gcode.3mf");
    }
    SECTION("no file of the job's name: NoFile, nothing downloaded")
    {
        SB::Push p     = printing_h2d();
        p.subtask_name = "Something else";
        CHECK(SB::tunnel_fetch(lib, target, p, dest, limits()).kind == SB::FetchKind::NoFile);
        for (const json& q : printer.p.requests) CHECK(q["cmdtype"] == TL::LIST_INFO);
    }
    SECTION("the size cap: by the listing, and by the download when the listing understates it")
    {
        CHECK(SB::tunnel_fetch(lib, target, printing_h2d(), dest, limits(job.size() - 1)).kind == SB::FetchKind::TooBig);
        CHECK(printer.p.requests.back()["cmdtype"] == TL::LIST_INFO); // never downloaded
        printer.p.requests.clear();
        printer.p.listed_size["/model/Benchy job.gcode.3mf"] = 10;
        printer.p.chunk                                       = 64;
        CHECK(SB::tunnel_fetch(lib, target, printing_h2d(), dest, limits(job.size() - 1)).kind == SB::FetchKind::TooBig);
        CHECK(printer.p.requests.back()["cmdtype"] == TL::FILE_DOWNLOAD);
    }
    SECTION("the deadline")
    {
        CHECK(SB::tunnel_fetch(lib, target, printing_h2d(), dest, limits(SB::FETCH_MAX_BYTES, -1)).kind == SB::FetchKind::Timeout);
    }
    SECTION("a printer with no conversation free; no LAN URL; no storage")
    {
        printer.p.open_result = 1;
        CHECK(SB::tunnel_fetch(lib, target, printing_h2d(), dest, limits()).kind == SB::FetchKind::Busy);
        printer.p.open_result = 0;
        CHECK(SB::tunnel_fetch(lib, SB::TunnelTarget{ "", { "" } }, printing_h2d(), dest, limits()).kind == SB::FetchKind::NoLan);
        CHECK(SB::tunnel_fetch(lib, SB::TunnelTarget{ PRETEND_URL, {} }, printing_h2d(), dest, limits()).kind == SB::FetchKind::NoFile);
    }
    SECTION("the placeholder library (no tunnel API)")
    {
        BambuLib empty;
        std::memset(&empty, 0, sizeof(empty));
        CHECK(SB::tunnel_fetch(empty, target, printing_h2d(), dest, limits()).kind == SB::FetchKind::NoTunnel);
    }
    SECTION("cancelled at exit")
    {
        SB::FetchLimits l = limits();
        l.cancelled       = []() { return true; };
        CHECK(SB::tunnel_fetch(lib, target, printing_h2d(), dest, l).kind == SB::FetchKind::Cancelled);
    }
}

TEST_CASE("Skip objects, fetch: the real fetch through the coordinator indexes the job", "[SkipObjects]")
{
    PrinterScope      printer;
    const BambuLib    lib = pretend_lib();
    printer.p.storages[""]["/Benchy job.gcode.3mf"] = job_bytes();
    TempDir           index, temp;
    SB::Fetcher       f([&lib](const SB::Push& push, const std::string& dest, const SB::FetchLimits& l) {
                      return SB::tunnel_fetch(lib, SB::TunnelTarget{ PRETEND_URL, { "" } }, push, dest, l);
                  },
                  options(index, temp));
    const SB::Push    p = printing_h2d({ 120 });
    auto              j = f.job(p, std::chrono::milliseconds(15000));
    REQUIRE(f.wait_idle(LONG_WAIT));
    j = f.job(p);
    REQUIRE_FALSE(j->unavailable.refused());
    CHECK(j->objects.size() == 3);
    const json row = SB::row_json(p, j.get());
    CHECK(row["skipped"] == 1);
    CHECK(SB::read_index(index.str(), p.dev_id).size() == 1);
    CHECK(temp.files() == 0);
}
