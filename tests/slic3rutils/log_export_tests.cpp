// Help > Export Logs (Utils/LogExport): which files a scope picks, masking of personal data, trimming
// to a size cap, and the ZIP that comes out. Everything here uses synthetic logs in a temp directory.

#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>

#include <algorithm>
#include <fstream>
#include <limits>
#include <map>
#include <random>
#include <sstream>
#include <string>

#include "libslic3r/miniz_extension.hpp"
#include "slic3r/Utils/LogExport.hpp"

namespace fs = boost::filesystem;
using namespace Slic3r::LogExport;

namespace {

bool contains(const std::string& h, const std::string& n) { return h.find(n) != std::string::npos; }

struct TempDir {
    fs::path path;
    TempDir()
    {
        path = fs::temp_directory_path() / fs::unique_path("edge_logexport_%%%%-%%%%-%%%%");
        fs::create_directories(path);
    }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_file(const fs::path& p, const std::string& content, std::time_t mtime = 0)
{
    fs::create_directories(p.parent_path());
    std::ofstream f(p.string(), std::ios::binary);
    f << content;
    f.close();
    if (mtime != 0)
        fs::last_write_time(p, mtime);
}

std::string random_text(size_t bytes, unsigned seed)
{
    std::mt19937 rng(seed);
    std::string  s;
    while (s.size() < bytes) {
        s += "[info]\t2026-01-01 10:00:00.000[Thread " + std::to_string(rng() % 9000) + "]:slice step " + std::to_string(rng()) + " took " +
             std::to_string(rng() % 1000) + " ms\n";
    }
    return s;
}

std::time_t local_time(int y, int mo, int d, int h, int mi, int s)
{
    std::tm t{};
    t.tm_year  = y - 1900;
    t.tm_mon   = mo - 1;
    t.tm_mday  = d;
    t.tm_hour  = h;
    t.tm_min   = mi;
    t.tm_sec   = s;
    t.tm_isdst = -1;
    return std::mktime(&t);
}

// Reads every entry of a ZIP: name -> content.
std::map<std::string, std::string> read_zip(const fs::path& zip)
{
    std::map<std::string, std::string> out;
    mz_zip_archive                     a;
    mz_zip_zero_struct(&a);
    REQUIRE(mz_zip_reader_init_file(&a, zip.string().c_str(), 0));
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&a); ++i) {
        mz_zip_archive_file_stat st;
        REQUIRE(mz_zip_reader_file_stat(&a, i, &st));
        size_t size = 0;
        void*  p    = mz_zip_reader_extract_to_heap(&a, i, &size, 0);
        REQUIRE(p != nullptr);
        out[st.m_filename] = std::string(static_cast<const char*>(p), size);
        mz_free(p);
    }
    mz_zip_reader_end(&a);
    return out;
}

} // namespace

TEST_CASE("LogExport: session names", "[LogExport]")
{
    CHECK(session_stem("2026-05-01-10-20-30.log.0") == "2026-05-01-10-20-30");
    CHECK(session_stem("2026-05-01-10-20-30.log") == "2026-05-01-10-20-30");
    CHECK(session_stem("2026-05-01-10-20-30.log.12") == "2026-05-01-10-20-30");
    CHECK(session_stem("hub.log.0").empty());
    CHECK(session_stem("python_Mon_Jan_01_10_00_00_123.log").empty());
    CHECK(session_stem("2026-05-01-10-20-30.log.").empty());
    CHECK(session_stem("2026-05-01-10-20-30.log.x").empty());

    CHECK(session_start_time("2026-05-01-10-20-30") == local_time(2026, 5, 1, 10, 20, 30));
    CHECK(session_start_time("garbage") == 0);

    CHECK(is_log_name("hub.log.3"));
    CHECK(is_log_name("edge-plugin-host.log"));
    CHECK(is_log_name("notes.txt"));
    CHECK_FALSE(is_log_name("debug_network_1.log.enc"));
    CHECK_FALSE(is_log_name("crash.dmp"));
    CHECK_FALSE(is_log_name("x.log.part"));
    CHECK_FALSE(is_log_name("config.json"));
}

TEST_CASE("LogExport: scopes pick the right files", "[LogExport]")
{
    TempDir     td;
    const auto  now   = local_time(2026, 5, 3, 12, 0, 0);
    const auto  s_old = local_time(2026, 4, 20, 9, 0, 0);
    const auto  s_mid = local_time(2026, 5, 2, 20, 0, 0); // 16 h before now
    const auto  s_new = local_time(2026, 5, 3, 11, 0, 0);
    const fs::path log = td.path / "log";
    write_file(log / "2026-04-20-09-00-00.log.0", "old session\n", s_old + 600);
    write_file(log / "2026-05-02-20-00-00.log.0", "mid session\n", s_mid + 600);
    write_file(log / "2026-05-03-11-00-00.log.0", "new session part 0\n", s_new + 300);
    write_file(log / "2026-05-03-11-00-00.log.1", "new session part 1\n", s_new + 900);
    write_file(log / "hub.log.0", "hub of the new session\n", s_new + 800);
    write_file(log / "hub_old.log.0", "an old hub log\n", s_old + 100);
    write_file(log / "python_Sun_May_03_11_00_01_99.log", "python\n", s_new + 700);
    write_file(log / "debug_network_x.log.enc", "encrypted", s_new + 700);
    write_file(td.path / "plugin_host" / "edge-plugin-host.log", "host\n", s_new + 650);

    const std::vector<SourceDir> dirs = {{log, "log/", false, false}, {td.path / "plugin_host", "plugin_host/", false, false}};
    const auto                   all  = list_candidates(dirs);
    REQUIRE(all.size() == 8); // the .enc file is not a candidate

    auto names = [](const std::vector<SourceFile>& v) {
        std::vector<std::string> n;
        for (const auto& f : v)
            n.push_back(f.zip_name);
        return n;
    };

    SECTION("last session")
    {
        const auto n = names(select_files(all, Scope::LastSession, now));
        CHECK(n == std::vector<std::string>{"log/2026-05-03-11-00-00.log.0", "log/2026-05-03-11-00-00.log.1", "log/hub.log.0",
                                            "log/python_Sun_May_03_11_00_01_99.log", "plugin_host/edge-plugin-host.log"});
    }
    SECTION("last 24 hours")
    {
        const auto n = names(select_files(all, Scope::Last24h, now));
        CHECK(n.size() == 6);
        CHECK(std::find(n.begin(), n.end(), "log/2026-05-02-20-00-00.log.0") != n.end());
        CHECK(std::find(n.begin(), n.end(), "log/2026-04-20-09-00-00.log.0") == n.end());
        CHECK(std::find(n.begin(), n.end(), "log/hub_old.log.0") == n.end());
    }
    SECTION("all logs")
    {
        CHECK(select_files(all, Scope::AllLogs, now).size() == 8);
    }
    SECTION("no app session log: falls back to the last 24 hours")
    {
        std::vector<SourceFile> only_hub;
        for (const auto& f : all)
            if (f.zip_name == "log/hub.log.0" || f.zip_name == "log/hub_old.log.0")
                only_hub.push_back(f);
        const auto n = names(select_files(only_hub, Scope::LastSession, now));
        CHECK(n == std::vector<std::string>{"log/hub.log.0"});
    }
}

TEST_CASE("LogExport: masking rules", "[LogExport]")
{
    MaskState st;
    st.user_names = {"fakeuser99"};
    st.host_names = {"FAKE-PC-77"};

    SECTION("IP addresses get a stable token, versions are left alone")
    {
        const std::string a = mask_line("[info] connect to 192.0.2.10 port 8883, peer 192.0.2.11, again 192.0.2.10", st);
        CHECK_FALSE(contains(a, "192.0.2.10"));
        CHECK_FALSE(contains(a, "192.0.2.11"));
        CHECK(contains(a, "ip#1 port 8883"));
        CHECK(contains(a, "peer ip#2"));
        CHECK(contains(a, "again ip#1"));
        // the same address in another file is the same token
        CHECK(contains(mask_line("device at 192.0.2.11 replied", st), "device at ip#2 replied"));
        const std::string v = mask_line("EdgeSlicer version 2.4.9.9 started, firmware 01.02.03.04", st);
        CHECK(contains(v, "2.4.9.9"));
        CHECK(contains(v, "01.02.03.04"));
        CHECK(mask_line("listening on 127.0.0.1:8080", st) == "listening on 127.0.0.1:8080");
    }
    SECTION("user name and computer name, in paths and alone")
    {
        const std::string a = mask_line("loading C:\\Users\\fakeuser99\\AppData\\Roaming\\EdgeSlicer\\x.json on FAKE-PC-77", st);
        CHECK_FALSE(contains(a, "fakeuser99"));
        CHECK_FALSE(contains(a, "FAKE-PC-77"));
        const std::string b = mask_line("logged in as Fakeuser99.", st);
        CHECK_FALSE(contains(b, "akeuser99"));
        // a longer word that merely contains the name is not touched
        CHECK(contains(mask_line("fakeuser99xyz", st), "fakeuser99xyz"));
    }
    SECTION("secrets and personal values")
    {
        const std::string a = mask_line("mqtt login access_code=12345678 dev_id=01P00A451601234 token=abcDEF123456", st);
        CHECK_FALSE(contains(a, "12345678"));
        CHECK_FALSE(contains(a, "01P00A451601234"));
        CHECK_FALSE(contains(a, "abcDEF123456"));
        const std::string b = mask_line("{\"password\": \"hunter2hunter2\", \"api_key\": \"sk-FAKEFAKEFAKE\", \"email\": \"someone@example.com\"}", st);
        CHECK_FALSE(contains(b, "hunter2hunter2"));
        CHECK_FALSE(contains(b, "sk-FAKEFAKEFAKE"));
        CHECK_FALSE(contains(b, "someone@example.com"));
        const std::string c = mask_line("Authorization: Bearer abc.def.ghi-FAKETOKEN and mail me at a.b@fake.example", st);
        CHECK_FALSE(contains(c, "FAKETOKEN"));
        CHECK_FALSE(contains(c, "a.b@fake.example"));
        const std::string d = mask_line("subscribe device/01P00A451601234/report", st);
        CHECK_FALSE(contains(d, "01P00A451601234"));
    }
    SECTION("addresses inside URLs and key=value: credentials gone, port and path stay")
    {
        const std::string a = mask_line("ssl://bblp:12345678@192.0.2.10:8883 and rtsp://bblp:12345678@192.0.2.10:322/streaming/live/1", st);
        CHECK_FALSE(contains(a, "12345678"));
        CHECK_FALSE(contains(a, "192.0.2.10"));
        CHECK(contains(a, ":8883"));
        CHECK(contains(a, ":322/streaming/live/1"));
        const std::string b = mask_line("GET http://192.0.2.10:7125/printer/info?token=abcSECRET1 ip=192.0.2.10 \"dev_ip\":\"192.0.2.10\"", st);
        CHECK_FALSE(contains(b, "abcSECRET1"));
        CHECK_FALSE(contains(b, "192.0.2.10"));
        CHECK(contains(b, ":7125/printer/info"));
    }
    SECTION("firmware versions with leading zeros are not addresses")
    {
        CHECK(contains(mask_line("{\"sw_ver\":\"01.08.02.00\",\"hw_ver\":\"AP05\"}", st), "01.08.02.00"));
    }
    SECTION("a very long line is masked without overflowing the regex stack")
    {
        std::string line = "{\"items\":[";
        for (int i = 0; i < 8000; ++i)
            line += "{\"id\":" + std::to_string(i) + ",\"n\":\"abc\"},";
        line += "],\"blob\":\"" + std::string(40000, 'A') + "\",\"access_code\":\"87654321\",\"host\":\"192.0.2.99\"}";
        REQUIRE(line.size() > 200000);
        const std::string out = mask_line(line, st);
        CHECK_FALSE(contains(out, "87654321"));
        CHECK_FALSE(contains(out, "192.0.2.99"));
        CHECK_FALSE(contains(out, "unscrubbable"));
        CHECK(out.rfind("{\"items\":[{\"id\":0", 0) == 0);
    }
    SECTION("whole text keeps its lines and line endings")
    {
        const std::string in  = "one 192.0.2.50\r\ntwo\n\nthree";
        const std::string out = mask_text(in, st);
        CHECK(std::count(out.begin(), out.end(), '\n') == 3);
        CHECK(contains(out, "\r\n"));
        CHECK_FALSE(contains(out, "192.0.2.50"));
        CHECK(out.substr(out.size() - 5) == "three");
    }
}

TEST_CASE("LogExport: trimming keeps head and tail", "[LogExport]")
{
    std::string text;
    for (int i = 0; i < 5000; ++i)
        text += "line number " + std::to_string(i) + " with some padding text\n";

    TrimInfo    ti;
    const auto  out = trim_to_budget(text, 20000, &ti);
    CHECK(out.size() <= 20000 + 300);
    CHECK(out.size() < text.size());
    CHECK(out.rfind("line number 0 with", 0) == 0);                     // head kept
    CHECK(contains(out, "line number 4999 with some padding text\n")); // tail kept
    CHECK(contains(out, "trimmed by Export Logs"));
    CHECK(ti.lines_removed > 0);
    CHECK(ti.bytes_removed + 20000 >= text.size() - 400);
    CHECK(out.back() == '\n');

    TrimInfo ti2;
    CHECK(trim_to_budget(text, text.size(), &ti2) == text);
    CHECK(ti2.bytes_removed == 0);
    CHECK(trim_to_budget("", 10) == "");
}

TEST_CASE("LogExport: per-file limit shares the budget by cutting the biggest files", "[LogExport]")
{
    CHECK(per_file_limit({100, 200, 300}, 1000) == std::numeric_limits<size_t>::max());
    const size_t l = per_file_limit({100000, 900000, 5000}, 300000, 1000);
    CHECK(l >= 100000 - 1);
    CHECK(std::min<size_t>(100000, l) + std::min<size_t>(900000, l) + 5000 <= 300000);
    CHECK(std::min<size_t>(100000, l + 1) + std::min<size_t>(900000, l + 1) + 5000 > 300000);
    CHECK(per_file_limit({50000, 50000}, 10, 4096) == 4096);
}

TEST_CASE("LogExport: the ZIP holds the last session, masked, under the cap", "[LogExport][slow]")
{
    TempDir     td;
    const auto  now   = local_time(2026, 5, 3, 12, 0, 0);
    const auto  s_new = local_time(2026, 5, 3, 11, 0, 0);
    const fs::path log = td.path / "log";

    // One huge, hard-to-compress session log plus a small hub log and an old session that must stay out.
    std::string big = "[info]\tversion banner EdgeSlicer 2.4.9.9\n" + random_text(3 * 1024 * 1024, 7) +
                      "[error]\tfinal line connect 192.0.2.77 access_code=87654321\n";
    write_file(log / "2026-05-03-11-00-00.log.0", big, s_new + 300);
    write_file(log / "hub.log.0", "hub peer 192.0.2.77 serial dev_id=01P00A451609999\n", s_new + 400);
    write_file(log / "2026-04-01-08-00-00.log.0", "OLD-SESSION-MARKER\n", local_time(2026, 4, 1, 9, 0, 0));
    const std::string original_before = big;

    ExportOptions opt;
    opt.dirs        = {{log, "log/", false, false}};
    opt.scope       = Scope::LastSession;
    opt.now         = now;
    opt.zip_path    = td.path / "out" / "logs.zip";
    opt.zip_cap     = 400000; // small cap so the test trims
    opt.app_version = "2.4.9.9";
    fs::create_directories(opt.zip_path.parent_path());

    const ExportResult r = build_export_zip(opt);
    REQUIRE(r.ok);
    CHECK(r.zip_size <= opt.zip_cap);
    CHECK(r.files_trimmed >= 1);
    CHECK(fs::file_size(opt.zip_path) == r.zip_size);
    CHECK_FALSE(fs::exists(opt.zip_path.string() + ".part"));

    const auto z = read_zip(opt.zip_path);
    REQUIRE(z.count("NOTE.txt") == 1);
    CHECK(contains(z.at("NOTE.txt"), "TRIMMED"));
    CHECK(contains(z.at("NOTE.txt"), "Last session"));
    REQUIRE(z.count("log/2026-05-03-11-00-00.log.0") == 1);
    REQUIRE(z.count("log/hub.log.0") == 1);
    CHECK(z.count("log/2026-04-01-08-00-00.log.0") == 0);

    const std::string& app = z.at("log/2026-05-03-11-00-00.log.0");
    CHECK(app.rfind("[info]\tversion banner", 0) == 0);        // head kept
    CHECK(contains(app, "final line connect ip#1"));            // tail kept and masked
    CHECK_FALSE(contains(app, "87654321"));
    CHECK_FALSE(contains(app, "192.0.2.77"));
    CHECK(contains(z.at("log/hub.log.0"), "hub peer ip#1"));  // same token in the other file
    CHECK_FALSE(contains(z.at("log/hub.log.0"), "01P00A451609999"));

    // the original on disk is untouched
    std::ifstream f((log / "2026-05-03-11-00-00.log.0").string(), std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    CHECK(ss.str() == original_before);
}

TEST_CASE("LogExport: a small export is not trimmed", "[LogExport]")
{
    TempDir     td;
    const fs::path log = td.path / "log";
    write_file(log / "2026-05-03-11-00-00.log.0", "[info]\thello 192.0.2.5\n", local_time(2026, 5, 3, 11, 5, 0));

    ExportOptions opt;
    opt.dirs     = {{log, "log/", false, false}};
    opt.scope    = Scope::AllLogs;
    opt.now      = local_time(2026, 5, 3, 12, 0, 0);
    opt.zip_path = td.path / "small.zip";

    const ExportResult r = build_export_zip(opt);
    REQUIRE(r.ok);
    CHECK(r.files_trimmed == 0);
    const auto z = read_zip(opt.zip_path);
    CHECK(contains(z.at("NOTE.txt"), "Nothing was trimmed."));
    CHECK(z.at("log/2026-05-03-11-00-00.log.0") == "[info]\thello ip#1\n");
}

TEST_CASE("LogExport: crash dumps are listed, never packed", "[LogExport]")
{
    TempDir     td;
    const fs::path log   = td.path / "log";
    const fs::path crash = td.path / "crash";
    write_file(log / "2026-05-03-11-00-00.log.0", "[info]\tx\n", local_time(2026, 5, 3, 11, 5, 0));
    write_file(crash / "EdgeSlicer_123_20260503_111500.dmp", std::string(2048, 'D'), local_time(2026, 5, 3, 11, 15, 0));
    write_file(crash / "EdgeSlicer_1_20260101_000000.dmp", std::string(2048, 'D'), local_time(2026, 1, 1, 0, 0, 0));

    ExportOptions opt;
    opt.dirs       = {{log, "log/", false, false}};
    opt.crash_dirs = {crash};
    opt.scope      = Scope::LastSession;
    opt.now        = local_time(2026, 5, 3, 12, 0, 0);
    opt.zip_path   = td.path / "c.zip";

    REQUIRE(build_export_zip(opt).ok);
    const auto z = read_zip(opt.zip_path);
    REQUIRE(z.count("crash_dumps.txt") == 1);
    CHECK(contains(z.at("crash_dumps.txt"), "EdgeSlicer_123_20260503_111500.dmp"));
    CHECK_FALSE(contains(z.at("crash_dumps.txt"), "EdgeSlicer_1_20260101_000000.dmp"));
    for (const auto& kv : z)
        CHECK_FALSE(contains(kv.first, ".dmp"));
}
