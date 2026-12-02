// Plugin imports, PR 1 (tests/design_plugin_downloads.md): files a plugin hands to EdgeSlicer are
// checked against its storage folder, opened without following links, copied into a folder no
// plugin can reach, and checked again on the copy. Plus D9: a hosted plugin's write inside the
// data folder but outside its storage folder is refused with a reason naming
// orca.host.plugin.storage().

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <chrono>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace pi = Slic3r::plugin_import;

namespace {

struct ScopedImportsRoot
{
    ScopedTemporaryDir tmp;
    explicit ScopedImportsRoot(const std::string& tag) : tmp("imports-" + tag) { pi::set_imports_root_for_testing(tmp.path() / "PluginImports"); }
    ~ScopedImportsRoot() { pi::set_imports_root_for_testing({}); }
    fs::path root() const { return tmp.path() / "PluginImports"; }
};

struct ScopedLimits
{
    explicit ScopedLimits(const pi::Limits& l) { pi::set_limits_for_testing(&l); }
    ~ScopedLimits() { pi::set_limits_for_testing(nullptr); }
};

void write_bytes(const fs::path& p, const std::string& bytes)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string read_bytes(const fs::path& p)
{
    std::ifstream in(p.string(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A binary STL with n triangles: 80-byte header, uint32 count, 50 bytes per triangle.
std::string binary_stl(uint32_t n, char fill = 'a')
{
    std::string s(80, 'h');
    for (int i = 0; i < 4; ++i)
        s.push_back(char((n >> (8 * i)) & 0xFF));
    s.append(size_t(50) * n, fill);
    return s;
}

std::string zip_bytes() { return std::string("PK\x03\x04", 4) + std::string(60, 'z'); }

std::string content_for(const std::string& name)
{
    const std::string lower = [&] {
        std::string s = name;
        for (char& c : s)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }();
    auto ends = [&](const char* ext) {
        const std::string e(ext);
        return lower.size() >= e.size() && lower.compare(lower.size() - e.size(), e.size(), e) == 0;
    };
    if (ends(".3mf") || ends(".zip"))
        return zip_bytes();
    if (ends(".step") || ends(".stp"))
        return "ISO-10303-21;\nHEADER;\nENDSEC;\n";
    if (ends(".obj"))
        return "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
    return binary_stl(2);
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

std::vector<fs::path> files_below(const fs::path& dir)
{
    std::vector<fs::path>     out;
    boost::system::error_code ec;
    if (!fs::exists(dir, ec))
        return out;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (fs::is_regular_file(it->symlink_status()))
            out.push_back(it->path());
    return out;
}

// Brings the plugin system up for one test (the idiom of test_plugin_lifecycle.cpp).
struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-python"};
    bool          initialized = PluginManager::instance().initialize();
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

// The two-folder layout every case uses: a data dir with two plugins' storage folders.
struct Fixture
{
    ScopedDataDir     data{"plugin-import"};
    ScopedImportsRoot imports{"staging"};
    fs::path          storage = data.plugin_scratch_dir("Import_Plugin");
    fs::path          other   = data.plugin_scratch_dir("Other_Plugin");
    Fixture() { pi::ImportGate::instance().reset_for_testing(); }
};

} // namespace

TEST_CASE("plugin import: lexical source checks", "[PluginImport]")
{
    Fixture         f;
    const fs::path& s = f.storage;

    CHECK(pi::lexical_source_refusal(s, s / "downloads" / "a.stl").empty());
    CHECK(pi::lexical_source_refusal(s, s / "a.stl").empty());

    SECTION("another plugin's storage folder") { CHECK_FALSE(pi::lexical_source_refusal(s, f.other / "a.stl").empty()); }
    SECTION("the data folder") { CHECK_FALSE(pi::lexical_source_refusal(s, f.data.dir / "a.stl").empty()); }
    SECTION("the storage folder itself") { CHECK_FALSE(pi::lexical_source_refusal(s, s).empty()); }
    SECTION("a relative path") { CHECK_FALSE(pi::lexical_source_refusal(s, fs::path("downloads") / "a.stl").empty()); }
    SECTION("dot-dot, even when it would land back inside")
    {
        CHECK_FALSE(pi::lexical_source_refusal(s, s / ".." / "Import_Plugin" / "a.stl").empty());
        CHECK_FALSE(pi::lexical_source_refusal(s, s / "downloads" / ".." / ".." / "Other_Plugin" / "a.stl").empty());
        CHECK_FALSE(pi::lexical_source_refusal(s, s / "." / "a.stl").empty());
    }
    SECTION("a sibling folder that shares the prefix")
    {
        CHECK_FALSE(pi::lexical_source_refusal(s, fs::path(s.string() + "_evil") / "a.stl").empty());
    }
#ifdef _WIN32
    SECTION("UNC and device paths")
    {
        CHECK_FALSE(pi::lexical_source_refusal(s, fs::path(L"\\\\server\\share\\a.stl")).empty());
        CHECK_FALSE(pi::lexical_source_refusal(s, fs::path(L"\\\\?\\") / s / "a.stl").empty());
    }
    SECTION("an alternate data stream") { CHECK_FALSE(pi::lexical_source_refusal(s, s / "a.stl:evil").empty()); }
    SECTION("case and separators do not matter")
    {
        std::wstring upper = (s / "a.stl").wstring();
        for (wchar_t& c : upper)
            c = (c == L'\\') ? L'/' : wchar_t(towupper(c));
        CHECK(pi::lexical_source_refusal(s, fs::path(upper)).empty());
    }
#endif
}

TEST_CASE("plugin import: a file in the storage folder is staged", "[PluginImport]")
{
    Fixture        f;
    const fs::path src = f.storage / "downloads" / "Benchy.stl";
    write_bytes(src, binary_stl(3));

    const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
    REQUIRE(r.ok);
    REQUIRE(r.skipped.empty());
    REQUIRE(r.files.size() == 1);
    CHECK(r.files[0].name == "Benchy.stl");
    CHECK(r.files[0].kind == pi::FileKind::Stl);
    CHECK(r.files[0].size == fs::file_size(src));
    CHECK(read_bytes(r.files[0].staged_path) == read_bytes(src));
    // The copy is in a staging folder below the imports root, not near the plugin.
    CHECK(r.batch_dir.parent_path() == pi::staging_root());
    CHECK(r.files[0].staged_path.parent_path() == r.batch_dir);
    // The plugin's file stays where it was.
    CHECK(fs::exists(src));

    SECTION("commit moves the copy into a session of the plugin's imports folder")
    {
        std::vector<fs::path> out;
        fs::path              session;
        std::string           error;
        REQUIRE(pi::commit_batch(r, "Import_Plugin", out, session, error));
        REQUIRE(out.size() == 1);
        CHECK(session.parent_path() == pi::plugin_imports_dir("Import_Plugin"));
        CHECK(session.filename().string().rfind("import_", 0) == 0);
        CHECK(out[0] == session / "Benchy.stl");
        CHECK(read_bytes(out[0]) == read_bytes(src));
        CHECK_FALSE(fs::exists(r.batch_dir));
    }
    SECTION("discard removes the batch")
    {
        pi::discard_batch(r);
        CHECK_FALSE(fs::exists(r.batch_dir));
        CHECK(fs::exists(src));
    }
}

TEST_CASE("plugin import: files outside the storage folder are refused", "[PluginImport]")
{
    Fixture        f;
    const fs::path theirs = f.other / "a.stl";
    const fs::path data   = f.data.dir / "a.stl";
    write_bytes(theirs, binary_stl(1));
    write_bytes(data, binary_stl(1));

    const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {theirs.string(), data.string(), "relative/a.stl"});
    REQUIRE(r.ok);
    CHECK(r.files.empty());
    CHECK(r.skipped.size() == 3);
    CHECK(files_below(r.batch_dir).empty());
    pi::discard_batch(r);
}

TEST_CASE("plugin import: links on the way are refused", "[PluginImport]")
{
    Fixture            f;
    ScopedTemporaryDir outside("import-outside");
    const fs::path     secret = outside.path() / "secret.stl";
    write_bytes(secret, binary_stl(1, 's'));

    SECTION("a file symlink to a file outside")
    {
        const fs::path            link = f.storage / "link.stl";
        boost::system::error_code ec;
        fs::create_symlink(secret, link, ec);
        if (ec) {
            WARN("file symlinks unavailable here; case skipped");
            return;
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {link.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        REQUIRE(r.skipped.size() == 1);
        pi::discard_batch(r);
    }
    SECTION("a dangling symlink")
    {
        const fs::path            link = f.storage / "dangling.stl";
        boost::system::error_code ec;
        fs::create_symlink(outside.path() / "missing.stl", link, ec);
        if (ec) {
            WARN("file symlinks unavailable here; case skipped");
            return;
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {link.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        pi::discard_batch(r);
    }
    SECTION("a junction or symlinked folder to outside")
    {
        const fs::path dir = f.storage / "linked";
        if (!make_dir_link(outside.path(), dir)) {
            WARN("directory links unavailable here; case skipped");
            return;
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {(dir / "secret.stl").string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        REQUIRE(r.skipped.size() == 1);
        pi::discard_batch(r);
    }
    SECTION("a junction or symlinked folder that points back inside the storage folder")
    {
        write_bytes(f.storage / "real" / "inside.stl", binary_stl(1));
        const fs::path dir = f.storage / "alias";
        if (!make_dir_link(f.storage / "real", dir)) {
            WARN("directory links unavailable here; case skipped");
            return;
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {(dir / "inside.stl").string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        pi::discard_batch(r);
    }
    SECTION("a second hard link")
    {
        const fs::path            a = f.storage / "a.stl";
        const fs::path            b = f.storage / "b.stl";
        boost::system::error_code ec;
        write_bytes(a, binary_stl(1));
        fs::create_hard_link(a, b, ec);
        if (ec) {
            WARN("hard links unavailable here; case skipped");
            return;
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {a.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        REQUIRE(r.skipped.size() == 1);
        CHECK(r.skipped[0].reason.find("hard link") != std::string::npos);
        pi::discard_batch(r);
    }
    SECTION("a folder named like a model")
    {
        fs::create_directories(f.storage / "folder.stl");
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {(f.storage / "folder.stl").string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        pi::discard_batch(r);
    }
    // Nothing from outside ever reached staging.
    for (const fs::path& p : files_below(pi::staging_root()))
        CHECK(read_bytes(p) != read_bytes(secret));
}

TEST_CASE("plugin import: v1 types are accepted", "[PluginImport]")
{
    Fixture           f;
    const std::string name = GENERATE(as<std::string>{}, "a.stl", "b.STL", "c.3mf", "d.step", "e.stp", "f.obj", "g.zip");
    DYNAMIC_SECTION("type " << name)
    {
        const fs::path src = f.storage / name;
        write_bytes(src, content_for(name));
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        INFO((r.skipped.empty() ? std::string() : r.skipped[0].reason));
        CHECK(r.files.size() == 1);
        pi::discard_batch(r);
    }
}

TEST_CASE("plugin import: other types and disguised names are refused", "[PluginImport]")
{
    Fixture           f;
    const std::string name = GENERATE(as<std::string>{}, "a.gcode", "b.exe", "c.lnk", "d.svg", "e.amf", "f.glb", "g.exe.stl",
                                      "h.gcode.3mf", "i.py.obj", "noext");
    DYNAMIC_SECTION("name " << name)
    {
        const fs::path src = f.storage / name;
        write_bytes(src, content_for(name));
        pi::FileKind kind;
        CHECK_FALSE(pi::file_kind_from_name(name, kind));
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        CHECK(r.skipped.size() == 1);
        pi::discard_batch(r);
    }
}

TEST_CASE("plugin import: a version-like stem is still a model", "[PluginImport]")
{
    pi::FileKind kind;
    CHECK(pi::file_kind_from_name("Benchy v1.2.stl", kind));
    CHECK(kind == pi::FileKind::Stl);
    CHECK(pi::file_kind_from_name("bracket.final.3mf", kind));
    CHECK(kind == pi::FileKind::ThreeMf);
}

#ifdef _WIN32
TEST_CASE("plugin import: reserved Windows names are defused", "[PluginImport]")
{
    Fixture f;
    // A plugin can create "COM1.stl" through a \\?\ path. Whatever happens to it, the name the
    // dialog and the imports folder get is never a device name.
    const std::wstring raw = L"\\\\?\\" + (f.storage / "COM1.stl").wstring();
    {
        HANDLE h = ::CreateFileW(raw.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            WARN("could not create a reserved-name file here; case skipped");
            return;
        }
        const std::string bytes = binary_stl(1);
        DWORD             written = 0;
        ::WriteFile(h, bytes.data(), DWORD(bytes.size()), &written, nullptr);
        ::CloseHandle(h);
    }
    const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {(f.storage / "COM1.stl").string()});
    REQUIRE(r.ok);
    for (const pi::StagedFile& file : r.files)
        CHECK(file.name == "_COM1.stl");
    CHECK(r.files.size() + r.skipped.size() == 1);
    pi::discard_batch(r);
    ::DeleteFileW(raw.c_str());
}
#endif

TEST_CASE("plugin import: content is checked on the copy", "[PluginImport]")
{
    Fixture f;

    SECTION("a text file named .3mf")
    {
        const fs::path src = f.storage / "fake.3mf";
        write_bytes(src, "hello, I am not a zip");
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        REQUIRE(r.skipped.size() == 1);
        CHECK(files_below(r.batch_dir).empty()); // the refused copy is gone
        pi::discard_batch(r);
    }
    SECTION("a binary STL whose size disagrees with its triangle count")
    {
        std::string bytes = binary_stl(4);
        bytes.resize(bytes.size() - 7);
        const fs::path src = f.storage / "short.stl";
        write_bytes(src, bytes);
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        CHECK(files_below(r.batch_dir).empty());
        pi::discard_batch(r);
    }
    SECTION("an empty file")
    {
        const fs::path src = f.storage / "empty.stl";
        write_bytes(src, "");
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        pi::discard_batch(r);
    }
}

TEST_CASE("plugin import: caps", "[PluginImport]")
{
    Fixture f;

    SECTION("33 files are refused as a whole, 0 too")
    {
        std::vector<std::string> paths;
        for (int i = 0; i < 33; ++i) {
            const fs::path p = f.storage / ("m" + std::to_string(i) + ".stl");
            write_bytes(p, binary_stl(1));
            paths.push_back(p.string());
        }
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, paths);
        CHECK_FALSE(r.ok);
        CHECK(r.files.empty());
        CHECK(r.batch_dir.empty());
        paths.pop_back();
        const pi::StageResult ok = pi::stage_files("Import_Plugin", f.storage, paths);
        CHECK(ok.ok);
        CHECK(ok.files.size() == 32);
        pi::discard_batch(ok);
        CHECK_FALSE(pi::stage_files("Import_Plugin", f.storage, {}).ok);
    }
    SECTION("a file over the size cap")
    {
        pi::Limits l;
        l.max_file_bytes = 1000;
        ScopedLimits   cap(l);
        const fs::path big   = f.storage / "big.stl";
        const fs::path small = f.storage / "small.stl";
        write_bytes(big, binary_stl(30));  // 1584 bytes
        write_bytes(small, binary_stl(2)); // 184 bytes
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {big.string(), small.string()});
        REQUIRE(r.ok);
        REQUIRE(r.files.size() == 1);
        CHECK(r.files[0].name == "small.stl");
        REQUIRE(r.skipped.size() == 1);
        CHECK(r.skipped[0].name == "big.stl");
        pi::discard_batch(r);
    }
    SECTION("a call over the total cap keeps the files that fit")
    {
        pi::Limits l;
        l.max_total_bytes = 1000;
        ScopedLimits   cap(l);
        const fs::path a = f.storage / "a.stl";
        const fs::path b = f.storage / "b.stl";
        const fs::path c = f.storage / "c.stl";
        write_bytes(a, binary_stl(10)); // 584
        write_bytes(b, binary_stl(10)); // 584: over the total
        write_bytes(c, binary_stl(2));  // 184: still fits
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {a.string(), b.string(), c.string()});
        REQUIRE(r.ok);
        REQUIRE(r.files.size() == 2);
        CHECK(r.files[0].name == "a.stl");
        CHECK(r.files[1].name == "c.stl");
        REQUIRE(r.skipped.size() == 1);
        CHECK(r.skipped[0].name == "b.stl");
        pi::discard_batch(r);
    }
#ifdef _WIN32
    SECTION("a file still open for writing (it could still grow) is refused")
    {
        const fs::path src = f.storage / "growing.stl";
        write_bytes(src, binary_stl(2));
        std::ofstream         writer(src.string(), std::ios::binary | std::ios::app);
        const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
        REQUIRE(r.ok);
        CHECK(r.files.empty());
        REQUIRE(r.skipped.size() == 1);
        CHECK(r.skipped[0].reason.find("open for writing") != std::string::npos);
        pi::discard_batch(r);
    }
#endif
}

TEST_CASE("plugin import: rewriting the source after staging changes nothing", "[PluginImport]")
{
    Fixture           f;
    const fs::path    src      = f.storage / "model.stl";
    const std::string original = binary_stl(2, 'o');
    write_bytes(src, original);
    const pi::StageResult r = pi::stage_files("Import_Plugin", f.storage, {src.string()});
    REQUIRE(r.files.size() == 1);

    write_bytes(src, binary_stl(5, 'x'));
    CHECK(read_bytes(r.files[0].staged_path) == original);

    std::vector<fs::path> out;
    fs::path              session;
    std::string           error;
    REQUIRE(pi::commit_batch(r, "Import_Plugin", out, session, error));
    CHECK(read_bytes(out[0]) == original);
}

TEST_CASE("plugin import: imports and staging are outside every plugin grant", "[PluginImport]")
{
    Fixture             f;
    PluginAuditManager& mgr = PluginAuditManager::instance();
    const fs::path      staged_file = pi::staging_root() / "abc" / "x.stl";
    const fs::path      kept_file   = pi::plugin_imports_dir("Import_Plugin") / "import_1" / "x.stl";

    CHECK(mgr.is_secret_store_path(pi::imports_root()));
    CHECK(mgr.is_secret_store_path(staged_file));
    CHECK(mgr.is_secret_store_path(kept_file));
    CHECK(PluginAuditManager::grant_reaches_secret_store(pi::imports_root().parent_path()));

    // Even a scoped root (as a grant on the parent folder would give) does not reach them.
    ScopedPluginAuditContext ctx("Import_Plugin");
    mgr.add_scoped_allowed_root(pi::imports_root().parent_path());
    CHECK_FALSE(mgr.check_hosted_path_access(staged_file, true).allowed);
    CHECK_FALSE(mgr.check_hosted_path_access(kept_file, false).allowed);
    CHECK_FALSE(mgr.check_path_access(kept_file, true).allowed);
}

TEST_CASE("plugin import: staging leftovers are removed at start", "[PluginImport]")
{
    Fixture            f;
    ScopedTemporaryDir outside("import-leftover-target");
    const fs::path     keep = outside.path() / "keep.txt";
    write_bytes(keep, "keep me");

    write_bytes(pi::staging_root() / "0123456789abcdef" / "old.stl", binary_stl(1));
    write_bytes(pi::staging_root() / "fedcba9876543210" / "nested" / "older.3mf", zip_bytes());
    const bool linked = make_dir_link(outside.path(), pi::staging_root() / "planted_link");
    // A finished import is not staging: it stays.
    write_bytes(pi::plugin_imports_dir("Import_Plugin") / "import_x" / "kept.stl", binary_stl(1));

    CHECK(pi::remove_staging_leftovers() >= 2);
    CHECK(files_below(pi::staging_root()).empty());
    CHECK_FALSE(fs::exists(pi::staging_root() / "0123456789abcdef"));
    if (linked)
        CHECK_FALSE(fs::exists(fs::symlink_status(pi::staging_root() / "planted_link")));
    CHECK(read_bytes(keep) == "keep me"); // the link was removed, not followed
    CHECK(fs::exists(pi::plugin_imports_dir("Import_Plugin") / "import_x" / "kept.stl"));
}

TEST_CASE("plugin import: bad plugin keys are refused", "[PluginImport]")
{
    Fixture        f;
    const fs::path src = f.storage / "a.stl";
    write_bytes(src, binary_stl(1));
    CHECK_FALSE(pi::stage_files("..", f.storage, {src.string()}).ok);
    CHECK_FALSE(pi::stage_files("a/b", f.storage, {src.string()}).ok);
    CHECK_FALSE(pi::stage_files("", f.storage, {src.string()}).ok);
    CHECK(pi::plugin_imports_dir("..").empty());
}

TEST_CASE("plugin import: one dialog at a time, rate limit, remembered Cancel", "[PluginImport]")
{
    pi::ImportGate& gate = pi::ImportGate::instance();
    gate.reset_for_testing();
    using Clock          = pi::ImportGate::Clock;
    const Clock::time_point t0 = Clock::now();
    std::string             reason;

    SECTION("a second call while the first is open is refused; another plugin is not affected")
    {
        REQUIRE(gate.try_begin("p", reason, t0));
        CHECK_FALSE(gate.try_begin("p", reason, t0));
        CHECK(reason.find("waiting") != std::string::npos);
        CHECK(gate.try_begin("q", reason, t0));
        gate.end("q", false, t0);
        gate.end("p", false, t0);
        CHECK(gate.try_begin("p", reason, t0));
        gate.end("p", false, t0);
    }
    SECTION("at most 6 calls a minute")
    {
        for (int i = 0; i < 6; ++i) {
            REQUIRE(gate.try_begin("p", reason, t0 + std::chrono::seconds(i)));
            gate.end("p", false, t0 + std::chrono::seconds(i));
        }
        CHECK_FALSE(gate.try_begin("p", reason, t0 + std::chrono::seconds(10)));
        CHECK(reason.find("a minute") != std::string::npos);
        CHECK(gate.try_begin("p", reason, t0 + std::chrono::seconds(61)));
        gate.end("p", false, t0 + std::chrono::seconds(61));
    }
    SECTION("a Cancel is remembered for a few seconds")
    {
        REQUIRE(gate.try_begin("p", reason, t0));
        gate.end("p", /*cancelled=*/true, t0);
        CHECK_FALSE(gate.try_begin("p", reason, t0 + std::chrono::seconds(1)));
        CHECK(reason.find("cancelled") != std::string::npos);
        CHECK(gate.try_begin("p", reason, t0 + std::chrono::seconds(6)));
        gate.end("p", false, t0 + std::chrono::seconds(6));
    }
    gate.reset_for_testing();
}

// ---- D9 --------------------------------------------------------------------------------------------

TEST_CASE("plugin import D9: hosted writes in the data folder outside storage are refused with a hint", "[PluginImport][audit]")
{
    ScopedDataDir       data("plugin-import-d9");
    PluginAuditManager& mgr = PluginAuditManager::instance();
    mgr.add_global_allowed_root(data_dir()); // as install_hook() does
    const fs::path storage = data.plugin_scratch_dir("D9_Plugin");

    ScopedPluginAuditContext ctx("D9_Plugin");
    mgr.add_scoped_allowed_root(storage); // as every hosted job does

    const fs::path model_downloads = data.dir / "model_downloads" / "x.stl";

    SECTION("the upstream model-search download folder")
    {
        const AuditDecision d = mgr.check_hosted_path_access(model_downloads, /*is_write=*/true);
        CHECK_FALSE(d.allowed);
        CHECK(d.reason == PluginAuditManager::hosted_write_outside_storage_reason());
        CHECK(d.reason.find("orca.host.plugin.storage()") != std::string::npos);
        // mkdir of the folder itself too
        CHECK_FALSE(mgr.check_hosted_path_access(data.dir / "model_downloads", true).allowed);
        // another plugin's storage folder
        CHECK_FALSE(mgr.check_hosted_path_access(data.plugin_scratch_dir("Other") / "x.stl", true).allowed);
    }
    SECTION("the plugin's own storage folder stays writable")
    {
        CHECK(mgr.check_hosted_path_access(storage / "downloads" / "x.stl", true).allowed);
        CHECK(mgr.check_hosted_path_access(storage / "downloads", true).allowed);
    }
    SECTION("reads are unchanged")
    {
        CHECK(mgr.check_hosted_path_access(model_downloads, /*is_write=*/false).allowed);
    }
    SECTION("the in-process answer is unchanged")
    {
        CHECK(mgr.check_path_access(model_downloads, true).allowed);
    }
    SECTION("a write pin inside the storage folder still covers its files")
    {
        mgr.pin_writes_to(storage, "pinned");
        CHECK(mgr.check_hosted_path_access(storage / "post.gcode", true).allowed);
        CHECK_FALSE(mgr.check_hosted_path_access(model_downloads, true).allowed);
        mgr.clear_write_pin();
    }
    SECTION("secret stores keep their own reason")
    {
        const AuditDecision d = mgr.check_hosted_path_access(data.dir / "hub" / "hub.json", true);
        CHECK_FALSE(d.allowed);
        CHECK(d.reason != PluginAuditManager::hosted_write_outside_storage_reason());
    }
}

TEST_CASE("plugin import D9: a saved fs_readwrite grant inside the data folder still allows the write", "[PluginImport][audit]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir       data("plugin-import-d9-grant");
    PluginAuditManager& mgr = PluginAuditManager::instance();
    mgr.add_global_allowed_root(data_dir());
    const fs::path granted = data.dir / "user_granted";
    fs::create_directories(granted);

    const fs::path plugin_dir = data.plugins_dir() / "D9_Granted";
    fs::create_directories(plugin_dir);
    write_bytes(plugin_dir / "D9_Granted.py", "# /// script\n# requires-python = \">=3.12\"\n# requires-orca-api = \"1.0.0\"\n#\n"
                                              "# [tool.orcaslicer.plugin]\n# name = \"D9 Granted\"\n# type = \"script\"\n# ///\nprint('x')\n");
    PluginInstallState state;
    state.installed_from           = "local";
    state.plugin_name              = "D9 Granted";
    state.enabled                  = true;
    state.permissions.fs_readwrite = {granted.string() + "/*"};
    REQUIRE(write_install_state(plugin_dir, state));
    PluginManager::instance().discover_plugins(/*async=*/false, /*clear=*/true);

    ScopedPluginAuditContext ctx("D9_Granted");
    CHECK(mgr.check_hosted_path_access(granted / "x.stl", true).allowed);
    const AuditDecision other = mgr.check_hosted_path_access(data.dir / "model_downloads" / "x.stl", true);
    CHECK_FALSE(other.allowed);
    CHECK(other.reason == PluginAuditManager::hosted_write_outside_storage_reason());
}
