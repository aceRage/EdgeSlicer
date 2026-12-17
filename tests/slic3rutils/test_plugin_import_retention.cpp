// Plugin imports, PR 3 (tests/design_plugin_downloads.md D8, D14): the imports clean-up removes
// only sessions EdgeSlicer recorded, older than the limit or past the per-plugin size cap, never
// through a link and never one in use; "Clear plugin data" and plugin removal never follow links.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/ZipWorkCleaner.hpp>
#include <libslic3r/ZipWorkDir.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>

#include <boost/filesystem.hpp>

#include <cstdlib>
#include <ctime>
#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace pi = Slic3r::plugin_import;

namespace {

constexpr std::time_t DAY = 24 * 60 * 60;
const std::string     ID  = "00112233445566778899aabbccddeeff";

struct ScopedImportsRoot
{
    ScopedTemporaryDir tmp;
    explicit ScopedImportsRoot(const std::string& tag) : tmp("imports-ret-" + tag) { pi::set_imports_root_for_testing(tmp.path() / "PluginImports"); }
    ~ScopedImportsRoot() { pi::set_imports_root_for_testing({}); }
    fs::path root() const { return tmp.path() / "PluginImports"; }
};

struct ScopedInstallId
{
    explicit ScopedInstallId(const std::string& id) { pi::set_install_id(id); }
    ~ScopedInstallId() { pi::set_install_id({}); }
};

void write_bytes(const fs::path& p, const std::string& bytes)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string binary_stl(uint32_t n)
{
    std::string s(80, 'h');
    for (int i = 0; i < 4; ++i)
        s.push_back(char((n >> (8 * i)) & 0xFF));
    s.append(size_t(50) * n, 'a');
    return s;
}

bool make_dir_link(const fs::path& target, const fs::path& link)
{
    boost::system::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    if (!ec)
        return true;
#ifdef _WIN32
    const std::string cmd = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    if (std::system(cmd.c_str()) == 0 && fs::exists(link))
        return true;
#endif
    return false;
}

// One import the way run_import makes it: staged from the plugin's storage, then committed.
fs::path import_once(const fs::path& storage, const std::string& key, const std::string& name, std::uint32_t triangles = 2)
{
    const fs::path src = storage / "downloads" / name;
    write_bytes(src, binary_stl(triangles));
    pi::StageResult staged = pi::stage_files(key, storage, {src.string()});
    REQUIRE(staged.ok);
    REQUIRE(staged.files.size() == 1);
    std::vector<fs::path> out;
    fs::path              session;
    std::string           error;
    REQUIRE(pi::commit_batch(staged, key, out, session, error));
    return session;
}

// Back-dates a session's record (the record is EdgeSlicer's; a test may rewrite it).
void age(const fs::path& session, std::time_t now, std::time_t days)
{
    std::string err;
    REQUIRE(ZipWorkCleaner::write_session_record(session.parent_path(), session, ID, err, now - days * DAY));
}

struct Fixture
{
    ScopedDataDir     data{"plugin-import-retention"};
    ScopedImportsRoot imports{"clean"};
    ScopedInstallId   id{ID};
    fs::path          storage = data.plugin_scratch_dir("Keep_Plugin");
};

} // namespace

TEST_CASE("plugin imports clean-up: an import is recorded and removed only once it is old", "[PluginImport]")
{
    Fixture           fx;
    const std::time_t now     = std::time(nullptr);
    const fs::path    old     = import_once(fx.storage, "Keep_Plugin", "old.stl");
    const fs::path    recent  = import_once(fx.storage, "Keep_Plugin", "recent.stl");
    const fs::path    in_use  = import_once(fx.storage, "Keep_Plugin", "plate.stl");
    const fs::path    index   = fx.imports.root() / "Keep_Plugin" / ZipWorkCleaner::index_dir_name();
    CHECK(fs::exists(index / (old.filename().string() + ZipWorkCleaner::record_ext())));
    age(old, now, 40);
    age(recent, now, 5);
    age(in_use, now, 40);

    // Things EdgeSlicer did not record are never touched.
    const fs::path stray_file   = fx.imports.root() / "Keep_Plugin" / "notes.txt";
    const fs::path stray_folder = fx.imports.root() / "Keep_Plugin" / "manual_20200101-000000";
    write_bytes(stray_file, "x");
    write_bytes(stray_folder / "a.stl", binary_stl(2));
    const fs::path other_root = fx.imports.root() / "not a plugin!";
    write_bytes(other_root / "x.stl", binary_stl(2));
    write_bytes(pi::staging_root() / "batch" / "x.stl", binary_stl(2));

    pi::CleanOptions o;
    o.now    = now;
    o.in_use = {in_use / "plate.stl"};
    const pi::CleanResult r = pi::clean_imports(o);
    CHECK(r.removed == 1);
    CHECK(r.failed == 0);
    CHECK_FALSE(fs::exists(old));
    CHECK(fs::exists(recent));
    CHECK(fs::exists(in_use));
    CHECK(fs::exists(stray_file));
    CHECK(fs::exists(stray_folder / "a.stl"));
    CHECK(fs::exists(other_root / "x.stl"));
    CHECK(fs::exists(pi::staging_root() / "batch" / "x.stl"));

    SECTION("Clean now removes everything not in use")
    {
        o.max_age_days = 0;
        o.now          = now + 1;
        CHECK(pi::clean_imports(o).removed == 1);
        CHECK_FALSE(fs::exists(recent));
        CHECK(fs::exists(in_use));
    }
}

TEST_CASE("plugin imports clean-up: without an install id nothing is recorded or removed", "[PluginImport]")
{
    Fixture fx;
    pi::set_install_id({});
    const fs::path s = import_once(fx.storage, "Keep_Plugin", "a.stl");
    CHECK_FALSE(fs::exists(fx.imports.root() / "Keep_Plugin" / ZipWorkCleaner::index_dir_name() /
                           (s.filename().string() + ZipWorkCleaner::record_ext())));
    pi::CleanOptions o;
    o.max_age_days = 0;
    o.now          = std::time(nullptr) + DAY;
    CHECK(pi::clean_imports(o).removed == 0);
    CHECK(fs::exists(s));
}

TEST_CASE("plugin imports clean-up: the per-plugin cap removes the oldest first", "[PluginImport]")
{
    Fixture           fx;
    const std::time_t now = std::time(nullptr);
    // About 50 KB each.
    const fs::path a = import_once(fx.storage, "Keep_Plugin", "a.stl", 1000);
    const fs::path b = import_once(fx.storage, "Keep_Plugin", "b.stl", 1000);
    const fs::path c = import_once(fx.storage, "Keep_Plugin", "c.stl", 1000);
    age(a, now, 3);
    age(b, now, 2);
    age(c, now, 1);
    // Another plugin's folder has its own cap.
    const fs::path other_storage = fx.data.plugin_scratch_dir("Other_Plugin");
    const fs::path other         = import_once(other_storage, "Other_Plugin", "z.stl", 1000);
    age(other, now, 9);

    pi::CleanOptions o;
    o.now                  = now;
    o.max_bytes_per_plugin = 120000; // three of ~50 KB: the oldest goes
    const pi::CleanResult r = pi::clean_imports(o);
    CHECK(r.removed == 1);
    CHECK(r.removed_for_size == 1);
    CHECK_FALSE(fs::exists(a));
    CHECK(fs::exists(b));
    CHECK(fs::exists(c));
    CHECK(fs::exists(other));
    CHECK(pi::folder_bytes(fx.imports.root() / "Keep_Plugin") <= 120000);
}

TEST_CASE("plugin imports clean-up: a recorded session that is a link is never followed", "[PluginImport]")
{
    Fixture           fx;
    const std::time_t now = std::time(nullptr);
    const fs::path    real = import_once(fx.storage, "Keep_Plugin", "a.stl"); // makes the folder, marker and index
    const fs::path    outside = fx.data.dir / "outside";
    write_bytes(outside / "keep.txt", "precious");
    const fs::path link = fx.imports.root() / "Keep_Plugin" / "linked_20200101-000000";
    if (!make_dir_link(outside, link))
        SKIP("cannot create a directory link here");
    std::string err;
    REQUIRE(ZipWorkCleaner::write_session_record(link.parent_path(), link, ID, err, now - 100 * DAY));
    age(real, now, 100);

    pi::CleanOptions o;
    o.now = now;
    pi::clean_imports(o);
    CHECK(fs::exists(outside / "keep.txt"));
    CHECK_FALSE(fs::exists(real));

    SECTION("a plugin folder that is itself a link is skipped")
    {
        const fs::path elsewhere = fx.data.dir / "elsewhere";
        fs::create_directories(elsewhere);
        std::string e2;
        REQUIRE(ZipWorkDir::ensure_root(elsewhere, e2));
        const fs::path victim = elsewhere / "victim_20200101-000000";
        write_bytes(victim / "keep.stl", binary_stl(2));
        REQUIRE(ZipWorkCleaner::write_session_record(elsewhere, victim, ID, e2, now - 100 * DAY));
        if (!make_dir_link(elsewhere, fx.imports.root() / "Linked_Plugin"))
            SKIP("cannot create a directory link here");
        pi::clean_imports(o);
        CHECK(fs::exists(victim / "keep.stl"));
    }
}

TEST_CASE("plugin data: Clear plugin data empties the storage folder without following links", "[PluginImport]")
{
    Fixture        fx;
    const fs::path outside = fx.data.dir / "outside_target";
    write_bytes(outside / "keep.txt", "precious");
    write_bytes(fx.storage / "downloads" / "a.stl", binary_stl(2));
    write_bytes(fx.storage / "cache" / "deep" / "b.bin", "bb");
    write_bytes(fx.storage / "settings.json", "{}");
    const bool linked = make_dir_link(outside, fx.storage / "planted");

    CHECK(pi::folder_bytes(fx.storage) > 0);
    std::size_t removed = 0;
    std::string error;
    REQUIRE(pi::clear_storage(fx.storage, removed, error));
    CHECK(fs::is_directory(fx.storage));
    CHECK(fs::is_empty(fx.storage));
    CHECK(removed >= 5);
    CHECK(fs::exists(outside / "keep.txt")); // the link went, its target did not
    if (!linked)
        WARN("no directory link in this environment: the planted-link part was not exercised");

    SECTION("a storage folder that is a link is refused")
    {
        const fs::path link = fx.data.dir / "storage_link";
        if (!make_dir_link(outside, link))
            SKIP("cannot create a directory link here");
        CHECK_FALSE(pi::clear_storage(link, removed, error));
        CHECK(fs::exists(outside / "keep.txt"));
    }
    SECTION("a missing folder is nothing to clear")
    {
        CHECK(pi::clear_storage(fx.data.dir / "never_made", removed, error));
    }
}

TEST_CASE("plugin data: removing a plugin's imports leaves other plugins and link targets alone", "[PluginImport]")
{
    Fixture        fx;
    const fs::path mine   = import_once(fx.storage, "Keep_Plugin", "a.stl");
    const fs::path theirs = import_once(fx.data.plugin_scratch_dir("Other_Plugin"), "Other_Plugin", "b.stl");
    const fs::path outside = fx.data.dir / "outside_imports";
    write_bytes(outside / "keep.txt", "precious");
    make_dir_link(outside, mine.parent_path() / "planted_20200101-000000");

    std::string error;
    REQUIRE(pi::remove_plugin_imports("Keep_Plugin", error));
    CHECK_FALSE(fs::exists(fx.imports.root() / "Keep_Plugin"));
    CHECK(fs::exists(theirs));
    CHECK(fs::exists(outside / "keep.txt"));
    CHECK_FALSE(pi::remove_plugin_imports("../escape", error));
}
