// "Run post-processing after slicing" (owner 2026-12-01, tests/design_postprocess_preview.md addendum), the Print half:
// - Print::post_process_gcode_after_slicing() edits the exported G-code in place, re-reads the preview's moves from it
//   and records the run with that export, so the export (a plain copy then) never runs the scripts again;
// - the record goes stale with any re-export: a post_process change, G-code loaded from a 3MF;
// - the preference invalidates only the export, only for a non-Bambu printer with something to run;
// - a failing script invalidates the export and throws ExportError.

#include <catch2/catch.hpp>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#include <chrono>
#include <thread>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "libslic3r/Exception.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/PostProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

using namespace Slic3r;

namespace {

std::string read_file(const std::string &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::string write_file(const boost::filesystem::path &p, const std::string &contents)
{
    boost::nowide::ofstream out(p.string().c_str(), std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    out << contents;
    out.close();
    return p.string();
}

size_t count_of(const std::string &haystack, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos; pos = haystack.find(needle, pos + needle.size()))
        ++n;
    return n;
}

// A G1 move per run, so the re-read preview has one more move than the slice; plus a marker line.
std::string write_stamp_script(const boost::filesystem::path &dir)
{
#ifdef _WIN32
    return write_file(dir / "ppafter_stamp.bat", "@echo off\r\n>>\"%~1\" echo PP_MARKER\r\n>>\"%~1\" echo G1 X1 Y1 F600\r\n");
#else
    const std::string path = write_file(dir / "ppafter_stamp.sh", "#!/bin/sh\nprintf 'PP_MARKER\\nG1 X1 Y1 F600\\n' >> \"$1\"\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
#endif
}

std::string write_fail_script(const boost::filesystem::path &dir)
{
#ifdef _WIN32
    return write_file(dir / "ppafter_fail.bat", "@echo off\r\nexit /b 4\r\n");
#else
    const std::string path = write_file(dir / "ppafter_fail.sh", "#!/bin/sh\nexit 4\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
#endif
}

std::string write_sleep_script(const boost::filesystem::path &dir)
{
#ifdef _WIN32
    return write_file(dir / "ppafter_sleep.bat", "@echo off\r\nping -n 31 127.0.0.1 >nul\r\n");
#else
    const std::string path = write_file(dir / "ppafter_sleep.sh", "#!/bin/sh\nsleep 30\n");
    REQUIRE(::chmod(path.c_str(), 0755) == 0);
    return path;
#endif
}

struct SlicedCube
{
    Print                print;
    Model                model;
    DynamicPrintConfig   config;
    GCodeProcessorResult result;
    std::string          path;

    explicit SlicedCube(const std::vector<std::string> &scripts)
    {
        config = DynamicPrintConfig::full_print_config();
        config.set_deserialize_strict({ { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" } });
        config.set_key_value("post_process", new ConfigOptionStrings(scripts));
        ModelObject *object = model.add_object();
        object->name        = "cube_10";
        object->add_volume(make_cube(10., 10., 10.));
        object->add_instance();
        object->ensure_on_bed();
        print.set_status_silent();
        for (ModelObject *o : model.objects)
            print.auto_assign_extruders(o);
        print.apply(model, config);
        path = Test::scratch_path().string();
        print.process();
        print.export_gcode(path, &result, nullptr);
        REQUIRE(print.is_step_done(psGCodeExport));
        REQUIRE(!result.moves.empty());
    }
    ~SlicedCube()
    {
        boost::system::error_code ec;
        boost::filesystem::remove(path, ec);
    }
};

} // namespace

TEST_CASE("Post-processing after slicing edits the G-code once, the preview re-reads it and the export reuses it",
          "[PostProcessor][PPAfterSlicing]")
{
    const boost::filesystem::path dir = Test::scratch_dir();
    SlicedCube cube({ write_stamp_script(dir) });
    const size_t      moves_before = cube.result.moves.size();
    const std::string raw          = read_file(cube.path);
    REQUIRE(count_of(raw, "PP_MARKER") == 0);
    CHECK_FALSE(cube.print.gcode_post_processed());

    const std::string seen = (dir / "cube_10.gcode").string();
    REQUIRE(cube.print.post_process_gcode_after_slicing(cube.path, seen, &cube.result));

    // In place: the preview's file is the edited one and its moves were re-read from it.
    const std::string processed = read_file(cube.path);
    CHECK(processed.compare(0, raw.size(), raw) == 0);
    CHECK(count_of(processed, "PP_MARKER") == 1);
    CHECK(cube.result.moves.size() > moves_before);
    CHECK(!cube.result.lines_ends.empty());

    // Recorded with this export, with the name the scripts saw.
    std::string seen_out, requested_out;
    REQUIRE(cube.print.gcode_post_processed(&seen_out, &requested_out));
    CHECK(seen_out == seen);
    CHECK(requested_out == seen);

    // What finalize_gcode() does then: no scripts, a copy of the file as it is. The export is the preview's G-code.
    const std::string export_path = (dir / "ppafter_export.gcode").string();
    std::string       error;
    REQUIRE(copy_file(cube.path, export_path, error, false) == SUCCESS);
    CHECK(read_file(export_path) == processed);
    CHECK(count_of(read_file(export_path), "PP_MARKER") == 1);
    boost::system::error_code ec;
    boost::filesystem::remove(export_path, ec);

    // .gcode.3mf packing of the same plate: marked, so no second run either.
    std::string      packed = cube.path;
    PackedGcodePlate plate;
    plate.gcode_file     = &packed;
    plate.config         = &cube.print.full_print_config();
    plate.post_processed = cube.print.gcode_post_processed();
    std::vector<PackedGcodePlate> plates(1, plate);
    std::vector<std::string>      tmp;
    REQUIRE_NOTHROW(post_process_packed_gcodes(plates, (dir / "ppafter.gcode.3mf").string(), tmp));
    CHECK(tmp.empty());
    CHECK(packed == cube.path);
    CHECK(read_file(cube.path) == processed);
}

TEST_CASE("The post-processed record goes stale when the G-code is exported again or loaded", "[PostProcessor][PPAfterSlicing]")
{
    const boost::filesystem::path dir = Test::scratch_dir();
    const std::string             script = write_stamp_script(dir);
    SlicedCube cube({ script });
    REQUIRE(cube.print.post_process_gcode_after_slicing(cube.path, cube.path, &cube.result));
    REQUIRE(cube.print.gcode_post_processed());

    SECTION("a post_process change invalidates the export (re-slice re-runs the scripts)")
    {
        DynamicPrintConfig changed = cube.config;
        changed.set_key_value("post_process", new ConfigOptionStrings({ script, script }));
        cube.print.apply(cube.model, changed);
        CHECK_FALSE(cube.print.is_step_done(psGCodeExport));
        CHECK_FALSE(cube.print.gcode_post_processed());
        // Exporting again: a fresh, unmarked G-code until post-processing runs on it.
        cube.print.process();
        cube.print.export_gcode(cube.path, &cube.result, nullptr);
        REQUIRE(cube.print.is_step_done(psGCodeExport));
        CHECK_FALSE(cube.print.gcode_post_processed());
        CHECK(count_of(read_file(cube.path), "PP_MARKER") == 0);
    }
    SECTION("G-code taken from a 3MF is never marked")
    {
        cube.print.set_gcode_file_ready();
        REQUIRE(cube.print.is_step_done(psGCodeExport));
        CHECK_FALSE(cube.print.gcode_post_processed());
    }
}

TEST_CASE("The preference invalidates only the export, only for a non-Bambu printer with scripts", "[PostProcessor][PPAfterSlicing]")
{
    const boost::filesystem::path dir = Test::scratch_dir();

    SECTION("non-Bambu with a script: a change re-exports")
    {
        SlicedCube cube({ write_stamp_script(dir) });
        CHECK_FALSE(cube.print.post_processes_after_slicing()); // a Print built outside the GUI keeps the old split
        CHECK(cube.print.set_post_process_after_slicing(true));
        CHECK(cube.print.post_processes_after_slicing());
        CHECK_FALSE(cube.print.is_step_done(psGCodeExport));
        CHECK(cube.print.is_step_done(posSlice)); // slicing results stay
        CHECK_FALSE(cube.print.set_post_process_after_slicing(true)); // no change, nothing to do
    }
    SECTION("non-Bambu without scripts: the G-code would be the same, nothing is invalidated")
    {
        SlicedCube cube({});
        CHECK_FALSE(cube.print.set_post_process_after_slicing(true));
        CHECK(cube.print.post_processes_after_slicing());
        CHECK(cube.print.is_step_done(psGCodeExport));
    }
    SECTION("Bambu: always after slicing, the preference changes nothing")
    {
        SlicedCube cube({ write_stamp_script(dir) });
        cube.print.is_BBL_printer() = true;
        CHECK(cube.print.post_processes_after_slicing());
        CHECK_FALSE(cube.print.set_post_process_after_slicing(true));
        CHECK_FALSE(cube.print.set_post_process_after_slicing(false));
        CHECK(cube.print.post_processes_after_slicing());
        CHECK(cube.print.is_step_done(psGCodeExport));
    }
}

TEST_CASE("A failing script after slicing invalidates the export and throws ExportError", "[PostProcessor][PPAfterSlicing]")
{
    const boost::filesystem::path dir = Test::scratch_dir();
    SlicedCube cube({ write_fail_script(dir) });
    CHECK_THROWS_AS(cube.print.post_process_gcode_after_slicing(cube.path, cube.path, &cube.result), Slic3r::ExportError);
    CHECK_FALSE(cube.print.is_step_done(psGCodeExport));
    CHECK_FALSE(cube.print.gcode_post_processed());
    // The slice itself stays.
    CHECK(cube.print.is_step_done(posSlice));
}

TEST_CASE("Without scripts post-processing after slicing does nothing", "[PostProcessor][PPAfterSlicing]")
{
    SlicedCube        cube({});
    const std::string raw = read_file(cube.path);
    CHECK_FALSE(cube.print.post_process_gcode_after_slicing(cube.path, cube.path, &cube.result));
    CHECK(read_file(cube.path) == raw);
    CHECK_FALSE(cube.print.gcode_post_processed());
}

TEST_CASE("Canceling the print during a script after slicing ends it promptly and invalidates the export",
          "[PostProcessor][PPAfterSlicing][D12]")
{
    // What an edit during a running script does (BackgroundSlicingProcess::stop_internal() cancels the print and
    // waits for the worker): the script is killed, the export is redone by the next slice.
    const boost::filesystem::path dir = Test::scratch_dir();
    SlicedCube cube({ write_sleep_script(dir) });
    std::thread canceler([&cube]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        cube.print.cancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_THROWS_AS(cube.print.post_process_gcode_after_slicing(cube.path, cube.path, &cube.result), Slic3r::CanceledException);
    canceler.join();
    const long long ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms < 4000); // the script would have slept 30 s
    cube.print.restart();
    CHECK_FALSE(cube.print.is_step_done(psGCodeExport));
    CHECK_FALSE(cube.print.gcode_post_processed());
}
