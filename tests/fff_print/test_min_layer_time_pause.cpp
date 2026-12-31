// Edge: the park-and-return block of consistent layer time's wait (GCode/MinLayerTimePause.hpp, named after the setting it
// was written for): where it parks, its dwell, and the G4 in the time estimate. Whole prints: test_consistent_layer_time*.cpp.
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/MinLayerTimePause.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

constexpr size_t NORMAL = static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal);

struct Wait
{
    int    layer;    // 0-based G-code layer (counted from the layer change tags)
    double seconds;  // from the G4 P
    Vec2d  park;     // the XY of the last move before the dwell
};

double word(const std::string &line, char letter, double fallback)
{
    const std::string body = line.substr(0, line.find(';'));
    const size_t      p    = body.find(std::string(" ") + letter);
    return p == std::string::npos ? fallback : std::atof(body.c_str() + p + 2);
}

std::vector<Wait> waits(const std::string &gcode)
{
    std::vector<Wait>  out;
    std::istringstream in(gcode);
    std::string        line;
    int                layer = -1;
    Vec2d              xy(0., 0.);
    bool               tagged = false;
    const std::string  layer_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change);
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == layer_tag)
            ++layer;
        else if (line.rfind(MinLayerTimePause::WAIT_COMMENT_TAG, 0) == 0)
            tagged = true;
        else if (line.rfind("G4 P", 0) == 0 && tagged) {
            out.push_back({ layer, std::atof(line.c_str() + 4) / 1000., xy });
            tagged = false;
        } else if (line.rfind("G1 ", 0) == 0 || line.rfind("G0 ", 0) == 0)
            xy = Vec2d(word(line, 'X', xy.x()), word(line, 'Y', xy.y()));
    }
    return out;
}

} // namespace

TEST_CASE("The dwell fills the time the layer lacks", "[MinLayerTimePause]")
{
    CHECK(MinLayerTimePause::dwell_gcode(10.f, 3.2f) == std::string(MinLayerTimePause::COMMENT_TAG) + " 6.80s\nG4 P6800\n");
    // Not worth stopping for less than half a second, and nothing when the layer is long enough.
    CHECK(MinLayerTimePause::dwell_gcode(10.f, 9.8f).empty());
    CHECK(MinLayerTimePause::dwell_gcode(10.f, 12.f).empty());
    CHECK(MinLayerTimePause::dwell_gcode(10.f, 0.f).find("G4 P10000\n") != std::string::npos);
}

TEST_CASE("The park position stays clear of the print", "[MinLayerTimePause]")
{
    MinLayerTimePause::Sites sites;
    sites.bed = BoundingBoxf(Vec2d(0., 0.), Vec2d(250., 250.));
    sites.objects.emplace_back(Vec2d(100., 100.), Vec2d(150., 150.));
    sites.objects.emplace_back(Vec2d(160., 20.), Vec2d(200., 60.));
    const auto everywhere = std::function<bool(const Vec2d &)>();
    auto clear = [&sites](const Vec2d &p) {
        for (const BoundingBoxf &b : sites.objects)
            if (b.inflated(MinLayerTimePause::OBJECT_MARGIN - 1e-3).contains(p))
                return false;
        return sites.bed.inflated(-MinLayerTimePause::EDGE_MARGIN + 1e-3).contains(p);
    };

    SECTION("away from the print: a free spot on the bed edge, the nearest one") {
        const auto p = MinLayerTimePause::park_point(sites, Vec2d(125., 140.), everywhere);
        REQUIRE(p);
        CHECK(clear(*p));
        const bool on_edge = std::abs(p->x() - 5.) < 1e-6 || std::abs(p->x() - 245.) < 1e-6 || std::abs(p->y() - 5.) < 1e-6 ||
                             std::abs(p->y() - 245.) < 1e-6;
        CHECK(on_edge);
        // The edge nearest to (125, 140) that is free is the back edge above the print.
        CHECK(p->y() == Approx(245.));
        CHECK(p->x() == Approx(125.));
    }
    SECTION("excluded areas and unreachable spots are skipped") {
        sites.exclusions.emplace_back(Vec2d(0., 0.), Vec2d(18., 28.));
        const auto p = MinLayerTimePause::park_point(sites, Vec2d(1., 1.),
                                                     [](const Vec2d &q) { return q.x() < 200.; });
        REQUIRE(p);
        CHECK(clear(*p));
        CHECK(!BoundingBoxf(Vec2d(0., 0.), Vec2d(18., 28.)).inflated(5.).contains(*p));
        CHECK(p->x() < 200.);
    }
    SECTION("clear of the prime tower too") {
        // The tower covers the point of the back edge above the print.
        sites.tower = BoundingBoxf(Vec2d(105., 220.), Vec2d(145., 250.));
        const auto p = MinLayerTimePause::park_point(sites, Vec2d(130., 200.), everywhere);
        REQUIRE(p);
        CHECK(clear(*p));
        CHECK(!sites.tower->inflated(MinLayerTimePause::OBJECT_MARGIN - 1e-3).contains(*p));
    }
}

// GCodeProcessor's dispatch read `case 4:` and never saw a G4. Every G4 wait counts in the estimate now: S seconds,
// P milliseconds (S wins when both are there, as in Marlin), a bare G4 is 0 s, a comment is not a G4.
TEST_CASE("G4 dwells count in the print time estimate", "[MinLayerTimePause][GCodeProcessor][G4]")
{
    const std::string tag = std::string(MinLayerTimePause::WAIT_COMMENT_TAG) + " 2.00s\n";
    auto total = [](const std::string &dwell, const std::string &start = std::string()) {
        std::string gcode = "G90\nM83\nM204 S1500\n" + start + "G1 Z0.2 F600\n;LAYER_CHANGE\nG1 X10 Y10 F6000\nG1 X20 Y10 E0.5 F1800\n" +
                            dwell + "G1 X20 Y20 E0.5 F1800\n";
        const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("edge_g4_%%%%%%%%.gcode");
        {
            boost::nowide::ofstream out(path.string(), std::ios::binary);
            out << gcode;
        }
        GCodeProcessor processor;
        processor.process_file(path.string());
        boost::filesystem::remove(path);
        // The result moves but cannot be copied or move-constructed: assign it, as test_gcodeprocessor_times does.
        GCodeProcessorResult result;
        result = std::move(processor.extract_result());
        return double(result.print_statistics.modes[NORMAL].time);
    };
    const double none = total("");
    // (The margin covers the stop the dwell forces between the two moves.)
    CHECK(total("G4 S2\n") - none == Approx(2.).margin(0.05));
    CHECK(total("G4 P500\n") - none == Approx(0.5).margin(0.05));
    CHECK(total("G4 P1500 ; Settle Pressure\n") - none == Approx(1.5).margin(0.05));
    // S wins over P.
    CHECK(total("G4 S1 P500\n") - none == Approx(1.).margin(0.05));
    CHECK(total("G4\n") - none == Approx(0.).margin(0.05));
    CHECK(total("G4 S0\n") - none == Approx(0.).margin(0.05));
    // A comment is not a G4.
    CHECK(total("; G4 S5\n;G4 P5000\n") - none == Approx(0.).margin(0.01));
    // Dwells in the start G-code count.
    CHECK(total("", "G4 S3\n") - total("") == Approx(3.).margin(0.05));
    // Many dwells (a tool change block) add up.
    std::string many;
    for (int i = 0; i < 10; ++i)
        many += "G4 P250\nG4 S1\n";
    CHECK(total(many) - none == Approx(12.5).margin(0.2));
    // A consistent layer time wait counts once: its tag adds nothing on top of its G4.
    CHECK(total(tag + "G4 S2\n") - none == Approx(2.).margin(0.05));
    CHECK(total(tag + "G4 P2000\n") - none == Approx(2.).margin(0.05));
    // ... and other dwells count too.
    CHECK(total(tag + "G4 S2\nG1 X30 Y20 F6000\nG4 S3\n") - total("G1 X30 Y20 F6000\n") == Approx(5.).margin(0.1));
}

TEST_CASE("Printing by object two spikes wait on every short layer, each beside itself", "[MinLayerTimePause][ConsistentLayerTime][PrintGCode]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "skirt_loops", 0 },
        { "brim_type", "no_brim" },
        { "slow_down_for_layer_cooling", "1" },
        { "slow_down_layer_time", "4" },
        { "slow_down_min_speed", "10" },
        { "machine_start_gcode", "" },
        { "machine_end_gcode", "" },
        { "exclude_object", "0" },
        { "gcode_label_objects", "0" },
        // The test arranges the objects around the origin: put the bed there too.
        { "printable_area", "-100x-100,100x-100,100x100,-100x100" },
        { "print_sequence", "by object" },
        { "consistent_layer_time", "1" },
        { "consistent_layer_time_target", "10" },
        { "consistent_layer_time_tolerance", "0.5" },
    });
    Print                     print;
    Model                     model;
    std::vector<TriangleMesh> meshes;
    meshes.emplace_back(its_make_cube(3., 3., 8.));
    meshes.emplace_back(its_make_cube(3., 3., 8.));
    init_print(std::move(meshes), print, model, config);
    const std::string         gcode  = Slic3r::Test::gcode(print);
    const Vec3d               origin = print.get_plate_origin();
    std::vector<BoundingBoxf> footprints;
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &instance : object->instances()) {
            const BoundingBoxf3 bb = const_cast<PrintInstance &>(instance).get_bounding_box();
            footprints.emplace_back(Vec2d(bb.min.x() - origin.x(), bb.min.y() - origin.y()),
                                    Vec2d(bb.max.x() - origin.x(), bb.max.y() - origin.y()));
        }
    REQUIRE(footprints.size() == 2);
    // No internal tag reaches the G-code.
    CHECK(gcode.find(";_MIN_LAYER_TIME_PAUSE") == std::string::npos);
    const std::vector<Wait> found = waits(gcode);
    // Both spikes wait on all their layers but the first and the last: 2 x 38.
    CHECK(found.size() == 76);
    for (const Wait &w : found) {
        CAPTURE(w.layer, w.seconds);
        CHECK(w.seconds >= MinLayerTimePause::MIN_PAUSE_S - 1e-3);
        CHECK(w.seconds <= 10. + 1e-3);
        bool beside_one = false;
        for (const BoundingBoxf &b : footprints) {
            CHECK(!b.inflated(MinLayerTimePause::OBJECT_MARGIN - 0.01).contains(w.park));
            beside_one = beside_one || b.inflated(MinLayerTimePause::OBJECT_MARGIN + 0.01).contains(w.park);
        }
        CHECK(beside_one);
    }
}
