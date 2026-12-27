// EDGE (consistent layer time, wait only): with more than one filament, or printing by object, the mode cannot even out
// the speeds, but a layer shorter than the target still waits for the rest. On real printer presets:
//  - each short layer waits for the rest of the target, for the same time as the removed minimum layer time pause;
//  - every extrusion, its feed rate and the fan are as with the mode off;
//  - the wait stands over the prime tower (Type 1 and Type 2), never below its top, else clear of the print; by object
//    beside the copy being printed, with room for the head next to the other copies and their towers.
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/MinLayerTimePause.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

PresetBundle &vendor_bundle(const std::string &vendor)
{
    static std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    static std::unique_ptr<PresetBundle>                        library;
    if (auto it = bundles.find(vendor); it != bundles.end())
        return *it->second;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("cltwait_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    if (!library) {
        library = std::make_unique<PresetBundle>();
        library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                               ForwardCompatibilitySubstitutionRule::EnableSilent);
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *(bundles[vendor] = std::move(bundle));
}

struct Machine
{
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament;
    Vec2d       bed;
    Vec2d       tower;
    bool        bbl;
};

// The Bambu-style tower (Type 1) and the Orca-style one (Type 2).
const Machine X1C{ "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", { 256., 256. }, { 30., 200. }, true };
const Machine U1{ "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle", { 270., 270. }, { 30., 210. }, false };

// Two filament slots; the cubes' infill uses `infill`.
DynamicPrintConfig machine_config(const Machine &m, bool tower)
{
    PresetBundle &b = vendor_bundle(m.vendor);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    b.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    b.filament_presets = std::vector<std::string>(2, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", tower ? "1" : "0" },
        { "wipe_tower_x", m.tower.x() },
        { "wipe_tower_y", m.tower.y() },
        { "wipe_tower_rotation_angle", 0 },
        { "layer_time_speed_smoothing", "off" },
        { "consistent_layer_time", 0 },
        // Tolerance 0.5 s: as short as the shortest wait.
        { "consistent_layer_time_tolerance", "0.5" },
    });
    return cfg;
}

DynamicPrintConfig with(DynamicPrintConfig config, std::initializer_list<ConfigBase::SetDeserializeItem> items)
{
    config.set_deserialize_strict(items);
    return config;
}

struct Wait
{
    int    layer;
    double seconds;
    Vec3d  park;
};

struct Sliced
{
    std::string                        gcode;
    GCodeProcessorResult               result;
    std::vector<StringObjectException> warnings;
    // The copies' footprints, bed coordinates.
    std::vector<BoundingBoxf>          footprints;
    std::vector<BoundingBoxf>          object_towers;
    double                             head_clearance { 0. };
    // Read from the G-code: the waits, the tower's extrusions and, per extruding move, the line, the
    // feed rate and the part fan in force.
    std::vector<Wait>                  waits;
    BoundingBoxf                       tower;
    bool                               under_tower { false };
    std::vector<std::string>           extrusions;
    int                                layers { 0 };
    double time() const { return result.print_statistics.modes[size_t(PrintEstimatedStatistics::ETimeMode::Normal)].time; }
    bool   warned(const char *text) const
    {
        return std::any_of(warnings.begin(), warnings.end(), [text](const StringObjectException &w) { return w.string.find(text) != std::string::npos; });
    }
};

bool word(const std::string &line, char letter, double &value)
{
    const size_t end = std::min(line.find(';'), line.size());
    for (size_t i = 1; i < end; ++i)
        if (line[i] == letter && line[i - 1] == ' ') {
            value = std::atof(line.c_str() + i + 1);
            return true;
        }
    return false;
}

bool starts_with(const std::string &s, const char *prefix) { return s.rfind(prefix, 0) == 0; }

void read_gcode(Sliced &out)
{
    std::istringstream in(out.gcode);
    Vec3d              pos    = Vec3d::Zero();
    double             f      = 0.;
    double             top    = 0.; // of the tower so far
    ExtrusionRole      role   = erNone;
    std::string        fan;
    bool               tagged = false;
    int                layer  = -1;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        double v = 0.;
        if (starts_with(line, ";LAYER_CHANGE") || starts_with(line, "; CHANGE_LAYER"))
            ++layer;
        else if (starts_with(line, ";TYPE:"))
            role = ExtrusionEntity::string_to_role(line.substr(6));
        else if (starts_with(line, "; FEATURE: "))
            role = ExtrusionEntity::string_to_role(line.substr(11));
        else if (starts_with(line, MinLayerTimePause::WAIT_COMMENT_TAG))
            tagged = true;
        else if (starts_with(line, "G4 ") && tagged && word(line, 'P', v)) {
            out.waits.push_back({ layer, v / 1000., pos });
            out.under_tower = out.under_tower || pos.z() < top - EPSILON;
            tagged          = false;
        } else if (starts_with(line, "M106 ") || starts_with(line, "M107"))
            fan = line;
        else if (starts_with(line, "G1 ") || starts_with(line, "G0 ") || starts_with(line, "G2 ") || starts_with(line, "G3 ")) {
            const bool moves = word(line, 'X', pos.x()) | word(line, 'Y', pos.y());
            word(line, 'Z', pos.z());
            word(line, 'F', f);
            // Relative extrusion on both printers.
            if (moves && word(line, 'E', v) && v > 0. && layer >= 0) {
                out.extrusions.push_back(line.substr(0, line.find(" F")) + " F" + std::to_string(f) + " " + fan);
                if (role == erWipeTower) {
                    out.tower.merge(Vec2d(pos.x(), pos.y()));
                    top = std::max(top, pos.z());
                }
            }
        }
    }
    out.layers = layer + 1;
}

// 20 x 20 x 2 mm cubes at `centers`: walls in filament 1, infill in filament `infill`.
void slice(Sliced &out, const Machine &m, const DynamicPrintConfig &config, int infill, const std::vector<Vec2d> &centers)
{
    Model model;
    for (size_t i = 0; i < centers.size(); ++i) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.1f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("wall_filament", 1);
        object->config.set("sparse_infill_filament", infill);
        object->config.set("solid_infill_filament", infill);
        object->add_instance()->set_offset(Vec3d(centers[i].x(), centers[i].y(), 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = m.bbl;
    print.apply(model, config);
    const StringObjectException error = print.validate(&out.warnings);
    INFO(error.string);
    REQUIRE(error.string.empty());
    out.gcode          = Test::gcode(print, out.result);
    out.head_clearance = sequential_clearance_radius(print.config());
    const ObjectTowerPlan plan = print.plan_object_towers();
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &instance : object->instances()) {
            const BoundingBoxf3 bb = const_cast<PrintInstance &>(instance).get_bounding_box();
            out.footprints.emplace_back(Vec2d(bb.min.x(), bb.min.y()), Vec2d(bb.max.x(), bb.max.y()));
            const ObjectTowerPlacement *tower = plan.find(&instance);
            BoundingBoxf                box;
            if (tower != nullptr && tower->placed)
                box = BoundingBoxf(unscale(tower->outline.bounding_box().min), unscale(tower->outline.bounding_box().max));
            out.object_towers.push_back(box);
        }
    read_gcode(out);
}

double distance(const BoundingBoxf &box, const Vec2d &p) { return (p - Vec2d(p.cwiseMax(box.min).cwiseMin(box.max))).norm(); }

std::string first_difference(const std::vector<std::string> &a, const std::vector<std::string> &b)
{
    for (size_t i = 0; i < std::min(a.size(), b.size()); ++i)
        if (a[i] != b[i])
            return "extrusion " + std::to_string(i) + ": " + a[i] + "   ||   " + b[i];
    return std::to_string(a.size()) + " and " + std::to_string(b.size()) + " extrusions";
}

// `dwells` seconds of wait, layer by layer, nothing else changed, and the waits in the time estimate.
void check_dwells(const Sliced &off, const std::vector<double> &dwells, const Sliced &wait)
{
    CHECK(off.waits.empty());
    REQUIRE(!wait.waits.empty());
    double              total = 0.;
    std::vector<double> seconds;
    for (const Wait &w : wait.waits) {
        seconds.push_back(w.seconds);
        total += w.seconds;
    }
    // The margin leaves room for small changes of the presets; the exact sum is short_layer_wait_gcode()'s case below.
    CHECK_THAT(seconds, Catch::Matchers::Approx(dwells).margin(3.));
    INFO(first_difference(off.extrusions, wait.extrusions));
    REQUIRE(!off.extrusions.empty());
    CHECK(wait.extrusions == off.extrusions);
    CAPTURE(total, wait.time(), off.time());
    CHECK(wait.time() - off.time() >= 0.95 * total);
    // None of the single-filament mode's records.
    CHECK(wait.gcode.find("CONSISTENT_LAYER_TIME t_raw") == std::string::npos);
    CHECK(wait.gcode.find("CONSISTENT_LAYER_TIME_SUMMARY") == std::string::npos);
    CHECK(wait.gcode.find("CLT_") == std::string::npos);
    CHECK(wait.gcode.find(";_MIN_LAYER_TIME_PAUSE") == std::string::npos);
}

} // namespace

TEST_CASE("A multi-filament print waits for the rest of the target", "[ConsistentLayerTime][WaitOnly][GCode][slow]")
{
    const Machine &m     = GENERATE(as<const Machine *>(), &X1C, &U1)[0];
    const bool     tower = GENERATE(true, false);
    CAPTURE(m.printer, tower);
    const DynamicPrintConfig base   = machine_config(m, tower);
    const std::vector<Vec2d> center = { 0.5 * m.bed };
    Sliced off, wait;
    slice(off, m, base, 2, center);
    slice(wait, m, with(base, { { "consistent_layer_time", 1 }, { "consistent_layer_time_target", 120 }, { "consistent_layer_time_wait", "prime_tower" } }), 2, center);
    REQUIRE(off.gcode.find("\nT1") != std::string::npos);
    REQUIRE(off.tower.defined == tower);
    // What the minimum layer time pause waited on these prints with 120 s, before it was removed.
    const std::vector<double> dwells =
        &m == &X1C ? (tower ? std::vector<double>{ 55.2, 56.2, 62.4, 63.0, 54.5, 61.1, 61.2, 61.1 } :
                              std::vector<double>{ 72.6, 72.7, 77.5, 76.9, 67.2, 72.5, 72.7, 72.7 }) :
                     (tower ? std::vector<double>{ 89.7, 91.3, 99.4, 100.3, 91.8, 97.8, 98.6, 100.2 } :
                              std::vector<double>{ 110.4, 110.0, 112.0, 112.0, 104.8, 110.1, 110.2, 110.0 });
    check_dwells(off, dwells, wait);
    // Every layer but the first and the last: also with the tower and the filament changes none takes 120 s by itself.
    CHECK(wait.waits.size() == size_t(wait.layers - 2));
    for (const Wait &w : wait.waits) {
        const Vec2d p(w.park.x(), w.park.y());
        CAPTURE(w.layer, p.x(), p.y(), w.park.z());
        if (tower) {
            CHECK(wait.tower.contains(p));
        } else {
            CHECK(distance(wait.footprints.front(), p) >= MinLayerTimePause::OBJECT_MARGIN - 0.01);
            CHECK(BoundingBoxf(Vec2d(0., 0.), m.bed).contains(p));
        }
    }
    CHECK_FALSE(wait.under_tower);
    CHECK(wait.warned("does not even out the speeds with more than one filament"));
    CHECK(wait.warned(tower ? "wait over the prime tower" : "wait away from the print"));
}

TEST_CASE("The wait of a multi-filament print follows its settings", "[ConsistentLayerTime][WaitOnly][GCode][slow]")
{
    const DynamicPrintConfig base   = with(machine_config(U1, true), { { "consistent_layer_time", 1 }, { "consistent_layer_time_target", 60 } });
    const std::vector<Vec2d> center = { 0.5 * U1.bed };
    Sliced off;
    slice(off, U1, with(base, { { "consistent_layer_time", 0 } }), 2, center);

    // Off, or every layer within the tolerance: the G-code is the mode-off one.
    Sliced wait_off;
    slice(wait_off, U1, with(base, { { "consistent_layer_time_wait", "off" } }), 2, center);
    CHECK(wait_off.waits.empty());
    CHECK(wait_off.extrusions == off.extrusions);
    CHECK(wait_off.warned("\"Wait for the rest\" is off"));
    Sliced tolerant;
    slice(tolerant, U1, with(base, { { "consistent_layer_time_target", 20 }, { "consistent_layer_time_tolerance", 30 } }), 2, center);
    CHECK(tolerant.waits.empty());
    CHECK(tolerant.extrusions == off.extrusions);

    // Away, from the fifth layer on.
    Sliced away;
    slice(away, U1, with(base, { { "consistent_layer_time_wait", "away" }, { "consistent_layer_time_start_layer", 5 } }), 2, center);
    REQUIRE(!away.waits.empty());
    CHECK(away.waits.front().layer == 4);
    for (const Wait &w : away.waits)
        CHECK(distance(away.tower, Vec2d(w.park.x(), w.park.y())) >= MinLayerTimePause::OBJECT_MARGIN - 1.);
    CHECK(away.warned("wait away from the print"));
}

TEST_CASE("A print by object waits beside each object", "[ConsistentLayerTime][WaitOnly][GCode][slow]")
{
    const Machine &m = GENERATE(as<const Machine *>(), &X1C, &U1)[0];
    // 1: one filament. 2: two, and a prime tower beside each copy.
    const int filaments = GENERATE(1, 2);
    CAPTURE(m.printer, filaments);
    const DynamicPrintConfig base    = with(machine_config(m, filaments == 2), { { "print_sequence", "by object" }, { "prime_tower_per_object", filaments == 2 ? 1 : 0 } });
    const std::vector<Vec2d> centers = { 0.5 * m.bed - Vec2d(55., 0.), 0.5 * m.bed + Vec2d(55., 0.) };
    Sliced off, wait;
    slice(off, m, base, filaments, centers);
    slice(wait, m, with(base, { { "consistent_layer_time", 1 }, { "consistent_layer_time_target", 120 } }), filaments, centers);
    // One copy's waits, as the minimum layer time pause had them with 120 s; the other's are the same within the margin.
    std::vector<double> dwells =
        &m == &X1C ? (filaments == 1 ? std::vector<double>{ 112.7, 112.6, 116.0, 116.0, 107.2, 112.6, 112.8, 112.6 } :
                                       std::vector<double>{ 55.2, 56.4, 62.3, 63.2, 54.4, 61.3, 61.1, 61.3 }) :
                     (filaments == 1 ? std::vector<double>{ 111.1, 111.1, 111.9, 111.9, 105.9, 111.1, 111.2, 111.1 } :
                                       std::vector<double>{ 90.0, 91.6, 99.5, 100.6, 92.0, 98.1, 98.9, 100.4 });
    for (size_t i = 0; i < 8; ++i)
        dwells.push_back(dwells[i]);
    check_dwells(off, dwells, wait);
    REQUIRE(wait.footprints.size() == 2);
    CHECK((wait.object_towers[0].defined && wait.object_towers[1].defined) == (filaments == 2));
    // Both copies wait on every layer but their first and last.
    CHECK(wait.waits.size() == size_t(wait.layers - 4));
    size_t beside[2] = { 0, 0 };
    for (const Wait &w : wait.waits) {
        const Vec2d  p(w.park.x(), w.park.y());
        const size_t current = distance(wait.footprints[0], p) < distance(wait.footprints[1], p) ? 0 : 1;
        CAPTURE(w.layer, p.x(), p.y(), current, wait.head_clearance);
        ++beside[current];
        CHECK(distance(wait.footprints[current], p) >= MinLayerTimePause::OBJECT_MARGIN - 0.01);
        CHECK(distance(wait.footprints[current], p) <= std::sqrt(2.) * MinLayerTimePause::OBJECT_MARGIN + 0.01);
        // The other copy, perhaps finished and taller than the head, is out of the head's way.
        CHECK(distance(wait.footprints[1 - current], p) >= wait.head_clearance - 0.01);
        if (const BoundingBoxf &tower = wait.object_towers[1 - current]; tower.defined)
            CHECK(distance(tower, p) >= std::min(wait.head_clearance, 40.) - 0.01);
    }
    CHECK(beside[0] == beside[1]);
    CHECK(wait.warned("does not even out the speeds when printing by object"));
}

TEST_CASE("Beside the current object the wait keeps the head away from the other copies", "[ConsistentLayerTime][WaitOnly]")
{
    MinLayerTimePause::Sites sites;
    sites.bed = BoundingBoxf(Vec2d(0., 0.), Vec2d(250., 250.));
    sites.objects.emplace_back(Vec2d(20., 100.), Vec2d(60., 140.));
    sites.objects.emplace_back(Vec2d(130., 100.), Vec2d(170., 140.));
    const auto everywhere = std::function<bool(const Vec2d &)>();

    SECTION("not the nearest point when the head would reach the other copy there")
    {
        // The nearest, between the two: 60 mm from the other copy.
        const auto nearest = MinLayerTimePause::wait_point_beside(sites, 1, 60., Vec2d(135., 120.), everywhere);
        REQUIRE(nearest);
        CHECK(nearest->x() == Approx(120.));
        const auto wait = MinLayerTimePause::wait_point_beside(sites, 1, 68., Vec2d(135., 120.), everywhere);
        REQUIRE(wait);
        CHECK(distance(sites.objects[0], *wait) >= 68.);
        CHECK(distance(sites.objects[1], *wait) >= MinLayerTimePause::OBJECT_MARGIN - 1e-6);
    }
    SECTION("the towers of the other copies count, the copy's own does not")
    {
        sites.object_towers.emplace_back(0, BoundingBoxf(Vec2d(60., 180.), Vec2d(120., 220.)));
        sites.object_towers.emplace_back(1, BoundingBoxf(Vec2d(140., 60.), Vec2d(160., 80.)));
        const auto wait = MinLayerTimePause::wait_point_beside(sites, 1, 60., Vec2d(131., 139.), everywhere);
        REQUIRE(wait);
        CHECK(distance(sites.object_towers[0].second, *wait) >= 60.);
    }
    SECTION("no point far enough: the furthest one")
    {
        const auto wait = MinLayerTimePause::wait_point_beside(sites, 1, 500., Vec2d(131., 120.), everywhere);
        REQUIRE(wait);
        CHECK(wait->x() == Approx(180.));
    }
    SECTION("nowhere free, or an unknown object: nothing")
    {
        CHECK_FALSE(MinLayerTimePause::wait_point_beside(sites, 1, 60., Vec2d(131., 120.), [](const Vec2d &) { return false; }));
        CHECK_FALSE(MinLayerTimePause::wait_point_beside(sites, 7, 60., Vec2d(131., 120.), everywhere));
    }
}

TEST_CASE("A short layer's wait", "[ConsistentLayerTime][WaitOnly]")
{
    using namespace MinLayerTimePause;
    const std::string tag = WAIT_COMMENT_TAG;
    CHECK(short_layer_wait_gcode(10.f, 2.f, 0.f, 3.2f) == tag + " 6.80s\nG4 P6800\n");
    // Within the tolerance of the target, unless it is under the filament's minimum layer time.
    CHECK(short_layer_wait_gcode(10.f, 2.f, 0.f, 8.5f).empty());
    CHECK(short_layer_wait_gcode(10.f, 2.f, 10.f, 8.5f) == tag + " 1.50s\nG4 P1500\n");
    // Under half a second is not worth a stop.
    CHECK(short_layer_wait_gcode(10.f, 0.f, 10.f, 9.8f).empty());
    CHECK(short_layer_wait_gcode(10.f, 2.f, 0.f, 12.f).empty());
    CHECK(parse_wait_tolerance(std::string(START_TAG) + " 12.000") < 0.f);
    CHECK(parse_wait_tolerance(std::string(START_TAG) + " 12.000" + WAIT_ARG + "2.500") == 2.5f);
}
