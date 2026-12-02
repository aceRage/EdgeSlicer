// "Run post-processing after slicing" (owner 2026-12-01, tests/design_postprocess_preview.md addendum).
// The libslic3r half: where post-processing runs, the in-place run with its host and output name, the rename a
// script asks for at slice time and how an export or upload applies it, and that packing a .gcode.3mf never runs
// the scripts again on G-code that was post-processed after slicing. The Print half (the record tied to the export,
// invalidation, preview reload) is tests/fff_print/test_post_process_after_slicing.cpp.

#include <catch2/catch.hpp>

#include "libslic3r/GCode/PostProcessor.hpp"
#include "libslic3r/Exception.hpp"
#include "libslic3r/PrintBase.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <chrono>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

using namespace Slic3r;

namespace {

struct TempDir
{
    boost::filesystem::path path;
    TempDir() : path(boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("edge_ppafter_%%%%%%%%"))
    {
        boost::filesystem::create_directories(path);
    }
    ~TempDir()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(path, ec);
    }
};

std::string write_file(const boost::filesystem::path &p, const std::string &contents)
{
    boost::nowide::ofstream out(p.string().c_str(), std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << contents;
    out.close();
    return p.string();
}

std::string read_file(const std::string &p)
{
    boost::nowide::ifstream in(p.c_str(), std::ios::binary);
    REQUIRE(in.good());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

size_t count_of(const std::string &haystack, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + needle.size()))
        ++n;
    return n;
}

DynamicPrintConfig config_with_scripts(const std::vector<std::string> &scripts)
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("post_process", new ConfigOptionStrings(scripts));
    return cfg;
}

// name: the script's file name without extension. body_win / body_sh: the script's lines after the header.
std::string write_script(const TempDir &dir, const std::string &name, const std::string &body_win, const std::string &body_sh)
{
#ifdef _WIN32
    (void)body_sh;
    return write_file(dir.path / (name + ".bat"), "@echo off\r\n" + body_win);
#else
    (void)body_win;
    const std::string path = write_file(dir.path / (name + ".sh"), "#!/bin/sh\n" + body_sh);
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
#endif
}

// Appends PP_MARKER (one per run) and what the script saw as host and output name.
std::string write_stamp_script(const TempDir &dir)
{
    // No leading ';' in a batch echo: cmd.exe treats it as a statement separator.
    return write_script(dir, "stamp",
                        ">>\"%~1\" echo PP_MARKER\r\n"
                        ">>\"%~1\" echo PP_HOST=%SLIC3R_PP_HOST%\r\n"
                        ">>\"%~1\" echo PP_NAME=%SLIC3R_PP_OUTPUT_NAME%\r\n",
                        "printf 'PP_MARKER\\n' >> \"$1\"\n"
                        "printf 'PP_HOST=%s\\n' \"$SLIC3R_PP_HOST\" >> \"$1\"\n"
                        "printf 'PP_NAME=%s\\n' \"$SLIC3R_PP_OUTPUT_NAME\" >> \"$1\"\n");
}

// Asks for another output file name through the Prusa rename channel ("<gcode>.output_name").
std::string write_rename_script(const TempDir &dir, const std::string &new_name)
{
    return write_script(dir, "rename",
                        ">\"%~1.output_name\" echo " + new_name + "\r\n",
                        "printf '%s\\n' '" + new_name + "' > \"$1.output_name\"\n");
}

std::string write_fail_script(const TempDir &dir)
{
    return write_script(dir, "fail", "exit /b 3\r\n", "exit 3\n");
}

} // namespace

TEST_CASE("Post-processing after slicing: Bambu printers always, other printers follow the preference", "[PostProcessor][PPAfterSlicing]")
{
    // BBL unchanged: in place after slicing whatever the preference says.
    CHECK(post_process_after_slicing(true, true));
    CHECK(post_process_after_slicing(true, false));
    // Other printers: the preference (default on) moves them to after slicing...
    CHECK(post_process_after_slicing(false, true));
    // ...and off restores the old split (scripts at export / upload / packing).
    CHECK_FALSE(post_process_after_slicing(false, false));
}

TEST_CASE("has_post_processing counts non-blank script lines only", "[PostProcessor][PPAfterSlicing]")
{
    CHECK_FALSE(has_post_processing(DynamicPrintConfig()));
    CHECK_FALSE(has_post_processing(config_with_scripts({})));
    CHECK_FALSE(has_post_processing(config_with_scripts({ "" })));
    CHECK_FALSE(has_post_processing(config_with_scripts({ "  ", "\r\n\t" })));
    CHECK(has_post_processing(config_with_scripts({ "", "script.py" })));
    // A selected plugin with no dispatcher registered (libslic3r only, flag-off builds) runs nothing.
    DynamicPrintConfig plugin_only;
    plugin_only.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({ "some.plugin" }));
    CHECK_FALSE(has_post_processing(plugin_only));
}

TEST_CASE("Blank script lines run nothing and leave the G-code alone", "[PostProcessor][PPAfterSlicing]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    std::string       requested;
    CHECK_FALSE(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ " " }), {}, requested));
    CHECK(read_file(gcode) == "; RAW\n");
    // The packing path too: no copy is made.
    std::string        path = gcode;
    DynamicPrintConfig cfg  = config_with_scripts({ "" });
    PackedGcodePlate   plate;
    plate.gcode_file = &path;
    plate.config     = &cfg;
    std::vector<PackedGcodePlate> plates(1, plate);
    std::vector<std::string>      tmp;
    REQUIRE_NOTHROW(post_process_packed_gcodes(plates, (dir.path / "out.gcode.3mf").string(), tmp));
    CHECK(path == gcode);
    CHECK(tmp.empty());
}

TEST_CASE("After slicing the scripts edit the mapped G-code in place with host File and the slice-time output name", "[PostProcessor][PPAfterSlicing]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    const std::string seen  = (dir.path / "Cube_PLA_10m.gcode").string();
    std::string       requested;
    REQUIRE(run_post_process_after_slicing(gcode, seen, config_with_scripts({ write_stamp_script(dir) }), {}, requested));
    const std::string out = read_file(gcode);
    // In place: the file the preview maps is the edited one, no ".pp" copy is left.
    CHECK(out.compare(0, 6, "; RAW\n") == 0);
    CHECK(count_of(out, "PP_MARKER") == 1);
    CHECK(out.find("PP_HOST=File") != std::string::npos);
    CHECK(out.find("PP_NAME=" + seen) != std::string::npos);
    CHECK_FALSE(boost::filesystem::exists(gcode + ".pp"));
    // No rename asked for: the requested name is the one the script saw.
    CHECK(requested == seen);
}

TEST_CASE("No double run: G-code post-processed after slicing is packed as it is", "[PostProcessor][PPAfterSlicing][3mf]")
{
    TempDir           dir;
    const std::string gcode  = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    const std::string script = write_stamp_script(dir);
    DynamicPrintConfig cfg   = config_with_scripts({ script });
    std::string        requested;
    // Slice time (preference on).
    REQUIRE(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), cfg, {}, requested));
    const std::string after_slicing = read_file(gcode);
    REQUIRE(count_of(after_slicing, "PP_MARKER") == 1);

    // Export plate sliced file: the plate is marked as post-processed, so nothing runs and no copy is made.
    std::string      path = gcode;
    PackedGcodePlate plate;
    plate.gcode_file     = &path;
    plate.config         = &cfg;
    plate.post_processed = true;
    std::vector<PackedGcodePlate> plates(1, plate);
    std::vector<std::string>      tmp;
    REQUIRE_NOTHROW(post_process_packed_gcodes(plates, (dir.path / "out.gcode.3mf").string(), tmp));
    CHECK(path == gcode);
    CHECK(tmp.empty());
    CHECK(read_file(gcode) == after_slicing);

    // Preference off (old behaviour): the plate is not marked, the scripts run on a copy at packing.
    const std::string raw2 = write_file(dir.path / "plate_2.gcode", "; RAW\n");
    std::string       path2 = raw2;
    PackedGcodePlate  plate2;
    plate2.gcode_file = &path2;
    plate2.config     = &cfg;
    std::vector<PackedGcodePlate> plates2(1, plate2);
    std::vector<std::string>      tmp2;
    REQUIRE_NOTHROW(post_process_packed_gcodes(plates2, (dir.path / "out2.gcode.3mf").string(), tmp2));
    REQUIRE(tmp2.size() == 1);
    CHECK(read_file(raw2) == "; RAW\n");
    CHECK(count_of(read_file(path2), "PP_MARKER") == 1);
    boost::system::error_code ec;
    boost::filesystem::remove(path2, ec);
}

TEST_CASE("A rename asked for at slice time is kept for the export, not applied to the mapped file", "[PostProcessor][PPAfterSlicing][Rename]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    const std::string seen  = (dir.path / "Cube.gcode").string();
    std::string       requested;
    REQUIRE(run_post_process_after_slicing(gcode, seen, config_with_scripts({ write_rename_script(dir, "Cube_renamed.gcode") }), {},
                                           requested));
    // A bare file name is joined to the folder of the name the script saw (Prusa's rule for host File).
    CHECK(boost::filesystem::path(requested) == dir.path / "Cube_renamed.gcode");
    // The mapped file keeps its name and the rename channel file is gone.
    CHECK(boost::filesystem::exists(gcode));
    CHECK_FALSE(boost::filesystem::exists(gcode + ".output_name"));

    // Export to a folder of the user's choice: the user's folder, the script's file name.
    const boost::filesystem::path export_dir = dir.path / "export";
    const std::string             export_path = (export_dir / "MyName.gcode").string();
    CHECK(boost::filesystem::path(apply_slice_time_rename(export_path, seen, requested, true)) == export_dir / "Cube_renamed.gcode");
    // Upload: the host folder stays, with '/' separators, only the file name changes.
    CHECK(apply_slice_time_rename("prints/sub/MyName.gcode", seen, requested, false) == "prints/sub/Cube_renamed.gcode");
    CHECK(apply_slice_time_rename("MyName.gcode", seen, requested, false) == "Cube_renamed.gcode");
}

TEST_CASE("apply_slice_time_rename: no rename, same folder and a folder of the script's own", "[PostProcessor][PPAfterSlicing][Rename]")
{
    namespace fs = boost::filesystem;
    const fs::path tmp      = fs::temp_directory_path();
    const std::string seen  = (tmp / "Cube.gcode").string();
    const std::string target = (tmp / "out" / "Mine.gcode").string();
    // Nothing asked for.
    CHECK(apply_slice_time_rename(target, seen, seen, true) == target);
    CHECK(apply_slice_time_rename(target, seen, "", true) == target);
    CHECK(apply_slice_time_rename("a/b.gcode", seen, seen, false) == "a/b.gcode");
    // A full path in the folder the script saw: only the file name counts.
    CHECK(fs::path(apply_slice_time_rename(target, seen, (tmp / "New.gcode").string(), true)) == tmp / "out" / "New.gcode");
    // A folder of the script's own (it existed at slice time): used as it is for a file export...
    const std::string elsewhere = (tmp / "elsewhere" / "New.gcode").string();
    CHECK(apply_slice_time_rename(target, seen, elsewhere, true) == elsewhere);
    // ...but an upload only takes the file name.
    CHECK(apply_slice_time_rename("a/b.gcode", seen, elsewhere, false) == "a/New.gcode");
}

TEST_CASE("A failing script after slicing throws ExportError", "[PostProcessor][PPAfterSlicing]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    std::string       requested;
    CHECK_THROWS_AS(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ write_fail_script(dir) }),
                                                   {}, requested),
                    Slic3r::ExportError);
}

// ---------------------------------------------------------------------------------------------
// D12 (owner 2026-12-01): scripts are cancellable, their output is captured and shown, and a cancel ends the
// script's whole process tree.
// ---------------------------------------------------------------------------------------------
namespace {

using Clock = std::chrono::steady_clock;

// Returns true from `after` on and remembers when it first did.
struct CancelAfter
{
    Clock::time_point                     start { Clock::now() };
    std::chrono::milliseconds             after;
    std::shared_ptr<std::atomic<int64_t>> first_true { std::make_shared<std::atomic<int64_t>>(0) };
    explicit CancelAfter(std::chrono::milliseconds a) : after(a) {}
    std::function<bool()> fn() const
    {
        auto s = start; auto a = after; auto f = first_true;
        return [s, a, f]() {
            const auto now = Clock::now();
            if (now - s < a)
                return false;
            int64_t expected = 0;
            f->compare_exchange_strong(expected, std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
            return true;
        };
    }
};

int64_t now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }

// A script that starts a background child writing "<gcode>.tick" about twice a second, then sleeps a minute.
std::string write_sleep_script(const TempDir &dir)
{
#ifdef _WIN32
    write_file(dir.path / "ticker.bat",
               "@echo off\r\n"
               ":loop\r\n"
               ">\"%~1.tick\" echo %TIME%\r\n"
               "ping -n 2 -w 500 127.0.0.1 >nul\r\n"
               "goto loop\r\n");
    return write_script(dir, "sleeper",
                        "start \"\" /b cmd /c \"\"" + (dir.path / "ticker.bat").string() + "\" \"%~1\"\"\r\n"
                        "ping -n 61 127.0.0.1 >nul\r\n",
                        "");
#else
    return write_script(dir, "sleeper", "",
                        "( while true; do date +%s%N > \"$1.tick\"; sleep 0.2; done ) &\n"
                        "sleep 60\n");
#endif
}

std::string tick_of(const std::string &gcode)
{
    boost::system::error_code ec;
    if (!boost::filesystem::exists(gcode + ".tick", ec))
        return std::string();
    return read_file(gcode + ".tick");
}

} // namespace

TEST_CASE("A failing script's output is shown in the error with its exit code", "[PostProcessor][PPAfterSlicing][D12]")
{
    TempDir           dir;
    const std::string gcode  = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    const std::string script = write_script(dir, "noisy",
                                            "echo PP_STDOUT_LINE\r\n"
                                            "echo PP_STDERR_LINE The filament is too wet 1>&2\r\n"
                                            "exit /b 5\r\n",
                                            "echo PP_STDOUT_LINE\n"
                                            "echo 'PP_STDERR_LINE The filament is too wet' 1>&2\n"
                                            "exit 5\n");
    std::string requested;
    try {
        run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ script }), {}, requested);
        FAIL("no exception");
    } catch (const Slic3r::ExportError &ex) {
        const std::string what = ex.what();
        CHECK(what.find("Error code: 5") != std::string::npos);
        CHECK(what.find("PP_STDERR_LINE The filament is too wet") != std::string::npos);
        CHECK(what.find("PP_STDOUT_LINE") != std::string::npos);
    }
}

TEST_CASE("A script with a lot of output neither blocks nor floods the error: the end is kept", "[PostProcessor][PPAfterSlicing][D12]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    // About 200 KB on stdout (more than a pipe holds), then the real error last.
    const std::string script = write_script(dir, "chatty",
                                            "for /L %%i in (1,1,4000) do echo filler line %%i 0123456789012345678901234567890123456789\r\n"
                                            "echo PP_LAST_ERROR 1>&2\r\n"
                                            "exit /b 7\r\n",
                                            "i=0; while [ $i -lt 4000 ]; do echo \"filler line $i 0123456789012345678901234567890123456789\"; i=$((i+1)); done\n"
                                            "echo PP_LAST_ERROR 1>&2\n"
                                            "exit 7\n");
    std::string requested;
    try {
        run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ script }), {}, requested);
        FAIL("no exception");
    } catch (const Slic3r::ExportError &ex) {
        const std::string what = ex.what();
        CHECK(what.find("Error code: 7") != std::string::npos);
        CHECK(what.find("PP_LAST_ERROR") != std::string::npos);
        CHECK(what.find("filler line 1 ") == std::string::npos); // the start was dropped
        CHECK(what.size() < 6000);
    }
}

TEST_CASE("A canceled script ends within a second with its children, and the run lock is free again", "[PostProcessor][PPAfterSlicing][D12][slow]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    const std::string script = write_sleep_script(dir);
    CancelAfter       cancel(std::chrono::milliseconds(2500));
    std::string       requested;
    const auto        t0 = Clock::now();
    CHECK_THROWS_AS(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ script }), cancel.fn(),
                                                   requested),
                    Slic3r::CanceledException);
    const int64_t ended = now_ms();
    REQUIRE(cancel.first_true->load() != 0);
    // The script would have slept a minute.
    const int64_t total_ms  = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
    const int64_t after_cancel_ms = ended - cancel.first_true->load();
    CHECK(total_ms < 15000);
    CHECK(after_cancel_ms < 1500);

    // The background child was started (it ticked) and was killed with the script: no more ticks.
    const std::string tick = tick_of(gcode);
    CHECK(!tick.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    CHECK(tick_of(gcode) == tick);

    // The process-wide run lock was released: another run starts at once (a stuck lock would time out here).
    CancelAfter guard(std::chrono::milliseconds(10000));
    REQUIRE(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ write_stamp_script(dir) }),
                                           guard.fn(), requested));
    CHECK(guard.first_true->load() == 0);
    CHECK(count_of(read_file(gcode), "PP_MARKER") == 1);
}

TEST_CASE("A canceled export-time script leaves no half-written copy behind", "[PostProcessor][PPAfterSlicing][D12]")
{
    TempDir           dir;
    const std::string raw  = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    std::string       path = raw;
    std::string       name = (dir.path / "out.gcode").string();
    CancelAfter       cancel(std::chrono::milliseconds(1500));
    CHECK_THROWS_AS(run_post_process_scripts(path, true, "File", name, config_with_scripts({ write_sleep_script(dir) }), cancel.fn()),
                    Slic3r::CanceledException);
    CHECK(path == raw);
    CHECK(read_file(raw) == "; RAW\n");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_FALSE(boost::filesystem::exists(raw + ".pp"));
    CHECK_FALSE(boost::filesystem::exists(raw + ".pp.output_name"));
}

TEST_CASE("A cancel before the script starts runs nothing", "[PostProcessor][PPAfterSlicing][D12]")
{
    TempDir           dir;
    const std::string gcode = write_file(dir.path / "plate_1.gcode", "; RAW\n");
    std::string       requested;
    CHECK_THROWS_AS(run_post_process_after_slicing(gcode, (dir.path / "Cube.gcode").string(), config_with_scripts({ write_stamp_script(dir) }),
                                                   [] { return true; }, requested),
                    Slic3r::CanceledException);
    CHECK(read_file(gcode) == "; RAW\n");
}
