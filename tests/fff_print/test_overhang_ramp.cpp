// EdgeSlicer, acceleration near overhangs (overhang_ramp_acceleration): on outer walls the lower acceleration is in force
// from before a slowed stretch until after it, and nothing else about the print changes.
//
// The slicing tests print a standing plate with two counterbored holes with the setting off and on, and compare the two
// move by move: the same line, flow and speeds, only the acceleration differs and some moves are cut in two.

#include <catch2/catch.hpp>

#include "test_data.hpp"

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/OverhangRamp.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/libslic3r.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// ---- the zones ---------------------------------------------------------------------------------------------------------

TEST_CASE("Overhang ramp zones reach as far as the speed change needs", "[OverhangRamp]")
{
    // 200 mm/s, slowed to 50 for 5 mm: (200^2 - 50^2) / (2 * 2000) = 9.375 mm, 11.72 with the margin.
    const std::vector<OverhangRampMove> moves{ { 50., 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } };
    for (bool closed : { false, true }) {
        INFO("closed " << closed);
        const auto zones = overhang_ramp_zones(moves, closed, 2000., 0.42);
        REQUIRE(zones.size() == 1);
        CHECK(zones[0].start == Approx(50. - 9.375 * OVERHANG_RAMP_MARGIN));
        CHECK(zones[0].end == Approx(55. + 9.375 * OVERHANG_RAMP_MARGIN));
    }
}

TEST_CASE("Overhang ramp zones: what counts as slowed", "[OverhangRamp]")
{
    CHECK(overhang_ramp_zones({}, true, 2000., 0.42).empty());
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 191., 200. }, { 50., 200., 200. } }, true, 2000., 0.42).empty());
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 190., 200. }, { 50., 200., 200. } }, true, 2000., 0.42).size() == 1);
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 50., 200. } }, true, 0., 0.42).empty());
    // A wall that is slow all along because of its own speed (a small perimeter) is not slowed.
    CHECK(overhang_ramp_zones({ { 20., 40., 40. }, { 5., 40., 40. } }, true, 2000., 0.42).empty());
    // A loop that is slowed all along is one zone.
    const auto whole = overhang_ramp_zones({ { 20., 50., 200. }, { 5., 20., 200. } }, true, 2000., 0.42);
    REQUIRE(whole.size() == 1);
    CHECK(whole[0].start == Approx(0.).margin(1e-9));
    CHECK(whole[0].end == Approx(25.));
}

TEST_CASE("Overhang ramp zones count from the speed the head can have", "[OverhangRamp]")
{
    // 10 mm/s, then 0.2 mm at 150: the head leaves them at sqrt(100 + 2 * 2000 * 0.2) = 30 mm/s, not at 150.
    const auto after = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 10., 200. }, { .2, 150., 200. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(after.size() == 1);
    CHECK(after[0].end == Approx(65.2 + (200. * 200. - 900.) / 4000. * OVERHANG_RAMP_MARGIN));
    // The same before it, mirrored.
    const auto before = overhang_ramp_zones({ { 60., 200., 200. }, { .2, 150., 200. }, { 5., 10., 200. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(before.size() == 1);
    CHECK(before[0].start == Approx(60. - (200. * 200. - 900.) / 4000. * OVERHANG_RAMP_MARGIN));
    // The wall's own speed is not the same all along (its width changes): the zone goes on until the head has it.
    const auto widths = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 10., 200. }, { 2., 150., 150. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(widths.size() == 1);
    CHECK(widths[0].end == Approx(65. + (200. * 200. - 100.) / 4000. * OVERHANG_RAMP_MARGIN));
}

TEST_CASE("Overhang ramp zones carry the speed through the next slowed stretch", "[OverhangRamp]")
{
    // 20 mm/s, 1 mm at the wall's speed, 1 mm at 180: the head is still at 91 mm/s there, sqrt(400 + 2 * 2000 * 2).
    const auto zones = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 20., 200. }, { 1., 200., 200. }, { 1., 180., 200. }, { 60., 200., 200. } },
                                           true, 2000., 0.42);
    REQUIRE(zones.size() == 1);
    CHECK(zones[0].end == Approx(67. + (200. * 200. - 8400.) / 4000. * OVERHANG_RAMP_MARGIN));
}

TEST_CASE("Overhang ramp zones of two close overhangs are one", "[OverhangRamp]")
{
    const auto zones = [](double between) {
        return overhang_ramp_zones({ { 50., 200., 200. }, { 5., 50., 200. }, { between, 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } },
                                   false, 2000., 0.42);
    };
    CHECK(zones(5.).size() == 1);   // the head never gets to the wall's speed
    CHECK(zones(15.).size() == 1);  // the margins meet
    CHECK(zones(23.4375 + 1.9).size() == 1); // less than OVERHANG_RAMP_MIN_GAP left
    CHECK(zones(23.4375 + 2.1).size() == 2);
}

TEST_CASE("Overhang ramp zones run on across the start of a loop", "[OverhangRamp]")
{
    // Slowed right behind the start: the lead-in is at the end of the loop.
    const std::vector<OverhangRampMove> moves{ { 2., 200., 200. }, { 5., 50., 200. }, { 93., 200., 200. } };
    const auto loop = overhang_ramp_zones(moves, true, 2000., 0.42);
    REQUIRE(loop.size() == 2);
    CHECK(loop[0].start == Approx(0.).margin(1e-9));
    CHECK(loop[0].end == Approx(7. + 9.375 * OVERHANG_RAMP_MARGIN));
    CHECK(loop[1].start == Approx(102. - 9.375 * OVERHANG_RAMP_MARGIN));
    CHECK(loop[1].end == Approx(100.));
    // An open wall starts there.
    const auto open = overhang_ramp_zones(moves, false, 2000., 0.42);
    REQUIRE(open.size() == 1);
    CHECK(open[0].start == Approx(0.).margin(1e-9));
    // A slowed stretch that holds the start itself.
    const auto over = overhang_ramp_zones({ { 2., 50., 200. }, { 96., 200., 200. }, { 2., 50., 200. } }, true, 2000., 0.42);
    REQUIRE(over.size() == 2);
    CHECK(over[0].end == Approx(2. + 9.375 * OVERHANG_RAMP_MARGIN));
    CHECK(over[1].start == Approx(98. - 9.375 * OVERHANG_RAMP_MARGIN));
}

TEST_CASE("Overhang ramp zone edges leave no short move", "[OverhangRamp]")
{
    // The zone would start at 38.28; a move ends 0.09 mm from there, and another 0.15 mm.
    const auto start = [](double first) {
        return overhang_ramp_zones({ { first, 200., 200. }, { 50. - first, 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } },
                                   false, 2000., 0.42).front().start;
    };
    CHECK(start(38.19) == Approx(38.19));
    CHECK(start(38.37) == Approx(38.37));
    CHECK(start(38.13) == Approx(50. - 9.375 * OVERHANG_RAMP_MARGIN));
}

// ---- in the G-code -----------------------------------------------------------------------------------------------------

namespace {

using Items = std::vector<ConfigBase::SetDeserializeItem>;

constexpr int WALL_ACC = 7000;
constexpr int RAMP_ACC = 2000;

TriangleMesh counterbore_plate()
{
    TriangleMesh mesh;
    REQUIRE(mesh.ReadSTLFile((std::string(TEST_DATA_DIR) + "/overhang_ramp/counterbore_plate.stl").c_str()));
    return mesh;
}

// Walls at 200 mm/s and 7000 mm/s2, overhangs at 50 / 30 / 10 mm/s, as the P3C's Standard process. Layer cooling is off, so
// the speeds are those the generator decided.
DynamicPrintConfig plate_config(const Items &items)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "gcode_flavor", "marlin2" },
        { "use_relative_e_distances", "1" },
        { "before_layer_change_gcode", "G92 E0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "outer_wall_speed", "200" },
        { "inner_wall_speed", "300" },
        { "bridge_speed", "50" },
        { "enable_overhang_speed", "1" },
        { "overhang_1_4_speed", "0" },
        { "overhang_2_4_speed", "50" },
        { "overhang_3_4_speed", "30" },
        { "overhang_4_4_speed", "10" },
        { "slowdown_for_curled_perimeters", "0" },
        { "slow_down_for_layer_cooling", "0" },
        { "slow_down_layers", "0" },
        { "small_perimeter_threshold", "0" },
        { "filament_max_volumetric_speed", "100" },
        { "default_acceleration", "10000" },
        { "outer_wall_acceleration", "7000" },
        { "inner_wall_acceleration", "9000" },
        { "bridge_acceleration", "50%" },
        { "travel_acceleration", "10000" },
        { "machine_max_acceleration_extruding", "20000,20000" },
        { "machine_max_acceleration_travel", "20000,20000" },
        { "machine_max_acceleration_x", "20000,20000" },
        { "machine_max_acceleration_y", "20000,20000" },
        { "wipe_on_loops", "0" },
        { "enable_arc_fitting", "0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "seam_position", "aligned" },
        { "gcode_label_objects", "0" },
    });
    for (const ConfigBase::SetDeserializeItem &item : items)
        config.set_deserialize_strict({ item });
    return config;
}

std::string slice_plate(const Items &items) { return Test::slice({ counterbore_plate() }, plate_config(items)); }

Items with(Items items, const std::string &ramp)
{
    items.push_back({ "overhang_ramp_acceleration", ramp });
    return items;
}

struct Move
{
    double      x0, y0, z0, x1, y1, z1, e;
    double      speed; // mm/s
    int         acc;   // the print acceleration in force
    std::string role;
    int         layer;
    int         wall;  // moves without a travel between them have the same number

    double length() const { return std::hypot(x1 - x0, y1 - y0); }
    bool   extrudes() const { return e > 0. && length() > 0.; }
};

// The XY moves of the print.
std::vector<Move> read_moves(const std::string &gcode)
{
    std::vector<Move>  out;
    std::istringstream in(gcode);
    std::string        line, role;
    double             x = 0., y = 0., z = 0., f = 0.;
    int                acc = 0, layer = -1, wall = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // At the end of the file, at its start for a Bambu printer.
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0)
            while (std::getline(in, line) && line.rfind("; CONFIG_BLOCK_END", 0) != 0) {}
        if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.rfind("; FEATURE: ", 0) == 0)
            role = line.substr(11);
        else if (line.rfind(";LAYER_CHANGE", 0) == 0 || line.rfind("; CHANGE_LAYER", 0) == 0) {
            ++layer;
            ++wall;
        }
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("M204 ", 0) == 0) {
            for (const char *word : { " P", " S" })
                if (const size_t pos = code.find(word); pos != std::string::npos)
                    acc = std::atoi(code.c_str() + pos + 2);
            continue;
        }
        if (const size_t pos = code.find(" ACCEL="); code.rfind("SET_VELOCITY_LIMIT", 0) == 0 && pos != std::string::npos) {
            acc = std::atoi(code.c_str() + pos + 7);
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        std::istringstream words(code.substr(3));
        std::string        w;
        Move               m{ x, y, z, x, y, z, 0., 0., acc, role, layer, wall };
        while (words >> w) {
            const double v = std::atof(w.c_str() + 1);
            switch (w[0]) {
            case 'X': m.x1 = v; break;
            case 'Y': m.y1 = v; break;
            case 'Z': m.z1 = v; break;
            case 'E': m.e = v; break;
            case 'F': f = v; break;
            default: break;
            }
        }
        m.speed = f / 60.;
        x       = m.x1;
        y       = m.y1;
        z       = m.z1;
        if (m.length() == 0.)
            continue;
        if (!m.extrudes())
            ++wall;
        out.push_back(m);
    }
    return out;
}

bool is_outer(const Move &m) { return m.role == "Outer wall"; }
bool is_wall(const Move &m) { return is_outer(m) || m.role == "Overhang wall"; }

// Outer walls: every run of wall extrusions that holds an outer wall move.
std::vector<std::vector<Move>> outer_walls(const std::vector<Move> &moves)
{
    std::map<int, std::vector<Move>> walls;
    std::set<int>                    outer;
    for (const Move &m : moves)
        if (m.extrudes() && is_wall(m)) {
            walls[m.wall].push_back(m);
            if (is_outer(m))
                outer.insert(m.wall);
        }
    std::vector<std::vector<Move>> out;
    for (auto &[id, wall] : walls)
        if (outer.count(id) > 0)
            out.push_back(std::move(wall));
    return out;
}

// The same print but for the acceleration of the outer walls: `on` may only cut moves of `off` in pieces.
void check_same_print(const std::vector<Move> &off, const std::vector<Move> &on)
{
    REQUIRE(off.size() > 1000);
    size_t      j = 0, wrong = 0, cut = 0, other_acc = 0;
    std::string first;
    for (size_t i = 0; i < off.size() && wrong == 0; ++i) {
        const Move &a      = off[i];
        double      length = 0., e = 0.;
        size_t      pieces = 0;
        bool        ok     = true;
        for (bool there = false; ok && !there; ++j, ++pieces) {
            if (j == on.size()) {
                ok = false;
                break;
            }
            const Move &b = on[j];
            ok            = b.role == a.role && b.layer == a.layer && std::abs(b.speed - a.speed) < 1e-3;
            length += b.length();
            e += b.e;
            there = std::hypot(b.x1 - a.x1, b.y1 - a.y1) < 1e-3 && std::abs(b.z1 - a.z1) < 2e-3 && length > a.length() - 2e-3;
            ok &= length < a.length() + 3e-3;
            if (!is_wall(a) && b.acc != a.acc)
                ++other_acc;
        }
        // Five decimals of E in every piece.
        ok &= std::abs(e - a.e) < 3e-5;
        cut += pieces > 0 ? pieces - 1 : 0;
        if (!ok) {
            std::ostringstream what;
            what << "layer " << a.layer << " " << a.role << " X" << a.x1 << " Y" << a.y1 << " F" << a.speed << " E" << a.e << " length " << a.length()
                 << ": pieces " << pieces << " length " << length << " E " << e;
            first = what.str();
            ++wrong;
        }
    }
    INFO(first);
    CHECK(wrong == 0);
    CHECK(j == on.size());
    CHECK(other_acc == 0);
    CHECK(cut > 0);
}

struct ZoneCount
{
    size_t walls = 0, with_zone = 0, steps = 0, in_zone = 0, outside = 0;
};

// The three rules, for every outer wall above the first layer: the lower acceleration at every step from or to a slowed
// stretch and all through it; the normal one again within the length the speed change needs plus the margin; and not
// before that length.
ZoneCount check_zones(const std::vector<Move> &moves, int ramp, int normal, bool scarf = false)
{
    ZoneCount n;
    size_t    step_wrong = 0, slow_wrong = 0, too_long = 0, too_short = 0, first_layer = 0, other = 0;
    double    longest = 0.;
    for (const std::vector<Move> &wall : outer_walls(moves)) {
        if (wall.front().layer <= 0) {
            first_layer += std::count_if(wall.begin(), wall.end(), [ramp](const Move &m) { return m.acc == ramp; });
            continue;
        }
        ++n.walls;
        double own = 0., slowest = 1e9, total = 0.;
        for (const Move &m : wall) {
            if (is_outer(m))
                own = std::max(own, m.speed);
            slowest = std::min(slowest, m.speed);
            total += m.length();
        }
        const auto slowed = [own](const Move &m) { return own - m.speed >= 10. - 0.02; };
        if (std::none_of(wall.begin(), wall.end(), slowed)) {
            other += std::count_if(wall.begin(), wall.end(), [normal](const Move &m) { return m.acc != normal; });
            continue;
        }
        ++n.with_zone;
        // The two ends of a loop meet, those of an open wall do not. A scarf joint lays the stretch at the seam twice, so
        // its zones do not run on across the start (on a short loop the ends meet all the same).
        const bool closed = !scarf && std::hypot(wall.front().x0 - wall.back().x1, wall.front().y0 - wall.back().y1) < 0.5;
        // The ends of the slowed stretches along the wall, and the speed there.
        std::vector<std::pair<double, double>> edges;
        double                                 pos = 0.;
        for (size_t i = 0; i < wall.size(); ++i) {
            if (slowed(wall[i])) {
                if (i == 0 || !slowed(wall[i - 1]))
                    edges.push_back({ pos, wall[i].speed });
                if (i + 1 == wall.size() || !slowed(wall[i + 1]))
                    edges.push_back({ pos + wall[i].length(), wall[i].speed });
            }
            pos += wall[i].length();
        }
        pos = 0.;
        for (size_t i = 0; i < wall.size(); ++i) {
            const Move &m = wall[i];
            if (i > 0 && std::abs(m.speed - wall[i - 1].speed) >= 10.) {
                ++n.steps;
                if (m.acc > ramp || wall[i - 1].acc > ramp)
                    ++step_wrong;
            }
            if (slowed(m) && m.acc > ramp)
                ++slow_wrong;
            if (!slowed(m)) {
                // Points along the move: a long one can be in the zones of two stretches.
                double    reach = 0., spare = 1e9;
                const int points = std::max(1, int(m.length() / 0.25));
                for (int k = 0; k <= points; ++k) {
                    const double at      = pos + m.length() * k / points;
                    double       nearest = 1e9;
                    for (const auto &[edge, speed] : edges)
                        for (double turn : closed ? std::vector<double>{ -total, 0., total } : std::vector<double>{ 0. }) {
                            nearest = std::min(nearest, std::abs(at - edge - turn));
                            spare   = std::min(spare, std::abs(at - edge - turn) - (m.speed * m.speed - speed * speed) / (2. * ramp));
                        }
                    reach = std::max(reach, nearest);
                }
                if (m.acc == ramp) {
                    ++n.in_zone;
                    longest = std::max(longest, reach);
                    // Moving to a point adds up to a quarter line width, and a gap can be closed.
                    if (reach > (own * own - slowest * slowest) / (2. * ramp) * OVERHANG_RAMP_MARGIN + 0.11 + 0.5 * OVERHANG_RAMP_MIN_GAP)
                        ++too_long;
                } else {
                    ++n.outside;
                    if (m.acc != normal)
                        ++other;
                    if (spare < -0.005) // the coordinates have three decimals
                        ++too_short;
                }
            }
            pos += m.length();
        }
    }
    INFO("walls " << n.walls << ", with a zone " << n.with_zone << ", steps " << n.steps << ", longest lead " << longest);
    CHECK(step_wrong == 0);
    CHECK(slow_wrong == 0);
    CHECK(too_long == 0);
    CHECK(too_short == 0);
    CHECK(first_layer == 0);
    CHECK(other == 0);
    return n;
}

// Without the lines that name the setting or the time of the slice.
std::string without_key(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        line, out;
    while (std::getline(in, line))
        if (line.find("overhang_ramp_acceleration") == std::string::npos && line.find("generated by") == std::string::npos)
            out += line + "\n";
    return out;
}

} // namespace

TEST_CASE("Acceleration near overhangs changes the acceleration of outer walls and nothing else", "[OverhangRamp]")
{
    struct Case
    {
        const char *name;
        Items       items;
    };
    const std::vector<Case> cases{
        { "Arachne", { { "wall_generator", "arachne" } } },
        { "Classic", { { "wall_generator", "classic" } } },
        { "Klipper", { { "wall_generator", "arachne" }, { "gcode_flavor", "klipper" } } },
        { "Marlin legacy", { { "wall_generator", "arachne" }, { "gcode_flavor", "marlin" } } },
        { "scarf seam", { { "wall_generator", "arachne" }, { "seam_slope_type", "all" }, { "seam_slope_conditional", "0" } } },
        { "overhang slowdown off", { { "wall_generator", "arachne" }, { "enable_overhang_speed", "0" } } },
    };
    for (const Case &c : cases)
        DYNAMIC_SECTION(c.name) {
            const std::vector<Move> off = read_moves(slice_plate(c.items));
            const std::vector<Move> on  = read_moves(slice_plate(with(c.items, "2000")));
            check_same_print(off, on);
            const ZoneCount n = check_zones(on, RAMP_ACC, WALL_ACC, std::string(c.name) == "scarf seam");
            CHECK(n.with_zone >= 5);
            CHECK(n.steps >= 10);
            CHECK(n.in_zone > 40);
            CHECK(n.outside > 20);
            // Off, the walls keep the full acceleration right up to the step.
            size_t off_wrong = 0;
            for (const std::vector<Move> &wall : outer_walls(off))
                for (const Move &m : wall)
                    off_wrong += m.layer > 0 && is_outer(m) && m.acc != WALL_ACC;
            CHECK(off_wrong == 0);
        }
}

TEST_CASE("Acceleration near overhangs on an open wall", "[OverhangRamp]")
{
    // A wall one line thick, 20 mm long and from half way up 60 mm: the first long line hangs over at both ends.
    TriangleMesh low = make_cube(20., 0.45, 4.), high = make_cube(60., 0.45, 4.);
    low.translate(20.f, 0.f, 0.f);
    high.translate(0.f, 0.f, 3.99f);
    low.merge(high);
    const std::string generator = GENERATE(as<std::string>{}, "arachne", "classic");
    INFO(generator);
    const Items items{ { "wall_generator", generator }, { "detect_thin_wall", "1" }, { "detect_overhang_wall", "1" } };
    const std::vector<Move> off = read_moves(Test::slice({ low }, plate_config(items)));
    const std::vector<Move> on  = read_moves(Test::slice({ low }, plate_config(with(items, "2000"))));
    REQUIRE(off.size() > 30);
    REQUIRE(on.size() >= off.size());
    const ZoneCount n = check_zones(on, RAMP_ACC, WALL_ACC);
    CHECK(n.walls > 10);
    CHECK(n.with_zone >= 1);
}

TEST_CASE("Acceleration near overhangs as a percentage is of the outer wall acceleration", "[OverhangRamp]")
{
    const std::vector<Move> on = read_moves(slice_plate({ { "overhang_ramp_acceleration", "30%" } }));
    CHECK(check_zones(on, 2100, WALL_ACC).with_zone > 10);
}

TEST_CASE("Acceleration near overhangs does nothing where it does not apply", "[OverhangRamp]")
{
    struct Case
    {
        const char *name;
        Items       items;
        const char *ramp;
    };
    const std::vector<Case> cases{
        { "0 is off", {}, "0" },
        { "acceleration control off", { { "default_acceleration", "0" } }, "2000" },
        { "spiral vase", { { "spiral_mode", "1" }, { "wall_loops", "1" }, { "top_shell_layers", "0" }, { "sparse_infill_density", "0%" } }, "2000" },
        { "not lower than the wall's own", {}, "7000" },
    };
    for (const Case &c : cases)
        DYNAMIC_SECTION(c.name) {
            const std::string off = without_key(slice_plate(c.items));
            REQUIRE(off.size() > 100000);
            CHECK(without_key(slice_plate(with(c.items, c.ramp))) == off);
        }
}

TEST_CASE("Acceleration near overhangs is set per object", "[OverhangRamp]")
{
    Print              print;
    Model              model;
    DynamicPrintConfig config = plate_config({});
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->add_volume(counterbore_plate());
        object->add_instance()->set_offset(Vec3d(100., 60. + 40. * i, 0.));
        if (i == 1)
            object->config.set_key_value("overhang_ramp_acceleration", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 2000., false } });
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    size_t in_zone[2] = { 0, 0 };
    for (const std::vector<Move> &wall : outer_walls(read_moves(Test::gcode(print))))
        for (const Move &m : wall)
            if (m.acc == RAMP_ACC)
                ++in_zone[m.y0 > 80. ? 1 : 0];
    CHECK(in_zone[0] == 0);
    CHECK(in_zone[1] > 100);
}

TEST_CASE("Acceleration near overhangs and the height slowdown: the lower acceleration wins", "[OverhangRamp]")
{
    // From 20 mm up no more than 1000 mm/s2; the hole in the middle is above that, the other one below.
    const Items items{ { "enable_height_slowdown", "1" }, { "slowdown_start_height", "20" }, { "slowdown_end_height", "20.1" },
                       { "slowdown_start_speed", "500" }, { "slowdown_end_speed", "500" }, { "slowdown_start_acc", "1000" }, { "slowdown_end_acc", "1000" } };
    const std::vector<Move> on = read_moves(slice_plate(with(items, "2000")));
    size_t low = 0, high = 0, high_wrong = 0;
    for (const std::vector<Move> &wall : outer_walls(on))
        for (const Move &m : wall)
            if (m.z1 < 19.9)
                low += m.acc == RAMP_ACC;
            else if (m.z1 > 20.3) {
                ++high;
                high_wrong += m.acc != 1000;
            }
    CHECK(low > 100);
    CHECK(high > 100);
    CHECK(high_wrong == 0);
}

TEST_CASE("Acceleration near overhangs is in the time estimate", "[OverhangRamp]")
{
    double time[3];
    int    i = 0;
    for (const char *ramp : { "0", "2000", "1000" }) {
        Print                print;
        Model                model;
        GCodeProcessorResult result;
        Test::init_print({ counterbore_plate() }, print, model, plate_config({ { "overhang_ramp_acceleration", ramp } }));
        Test::gcode(print, result);
        time[i++] = result.print_statistics.modes.front().time;
    }
    INFO(time[0] << " s, " << time[1] << " s, " << time[2] << " s");
    CHECK(time[1] > time[0] + 1.);
    CHECK(time[2] > time[1] + 1.);
    CHECK(time[2] < time[0] * 1.2);
}

TEST_CASE("Acceleration near overhangs keeps arcs on walls without a zone", "[OverhangRamp]")
{
    // A cylinder on a narrower one: arcs all the way up, but for the slowed walls where it gets wider.
    TriangleMesh low = make_cylinder(10., 4.), high = make_cylinder(10.25, 4.);
    high.translate(0.f, 0.f, 3.99f);
    low.merge(high);
    const auto arcs = [&low](const char *ramp) {
        const std::string gcode = Test::slice({ low }, plate_config({ { "enable_arc_fitting", "1" }, { "overhang_ramp_acceleration", ramp } }));
        size_t            n     = 0;
        for (const char *arc : { "\nG2 ", "\nG3 " })
            for (size_t pos = gcode.find(arc); pos != std::string::npos; pos = gcode.find(arc, pos + 1))
                ++n;
        return n;
    };
    const size_t off = arcs("0");
    REQUIRE(off > 50);
    CHECK(arcs("2000") > off * 8 / 10);
}

TEST_CASE("Adaptive pressure advance is evaluated for the acceleration near overhangs", "[OverhangRamp][AdaptivePA]")
{
    const std::string overhangs = GENERATE(as<std::string>{}, "0", "1");
    INFO("adaptive_pressure_advance_overhangs " << overhangs);
    // The PA depends on the acceleration only.
    const Items items{ { "enable_pressure_advance", "1" }, { "adaptive_pressure_advance", "1" }, { "pressure_advance", "0.1" },
                       { "adaptive_pressure_advance_overhangs", overhangs }, { "gcode_comments", "1" } };
    DynamicPrintConfig config = plate_config(with(items, "2000"));
    config.option<ConfigOptionStrings>("adaptive_pressure_advance_model")->values = {
        "0.060,0.1,1000\n0.060,5,1000\n0.060,50,1000\n0.020,0.1,10000\n0.020,5,10000\n0.020,50,10000" };
    std::istringstream in(Test::slice({ counterbore_plate() }, config));
    const std::regex   tag(R"(^; PA_CHANGE:T0 .* ACCEL:(\d+) )");
    std::string        line, role;
    std::smatch        m;
    int                acc = 0, tagged = 0;
    size_t             wrong = 0, ramp_tags = 0, normal_tags = 0, checked = 0;
    std::string        first;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.rfind("M204 P", 0) == 0)
            acc = std::atoi(line.c_str() + 6);
        else if (std::regex_search(line, m, tag)) {
            tagged = std::atoi(m[1].str().c_str());
            if (role == "Outer wall")
                ++(tagged == RAMP_ACC ? ramp_tags : normal_tags);
        } else if (line.rfind("G1 X", 0) == 0 && line.find(" E") != std::string::npos && line.find(" E-") == std::string::npos &&
                   (role == "Outer wall" || role == "Overhang wall")) {
            ++checked;
            if (tagged != acc && wrong++ == 0)
                first = "tag " + std::to_string(tagged) + " at " + std::to_string(acc) + ": " + line;
        }
    }
    INFO(first);
    CHECK(checked > 1000);
    CHECK(wrong == 0);
    CHECK(ramp_tags > 20);
    CHECK(normal_tags > 20);
}

TEST_CASE("Skipping an object on a Bambu printer leaves the acceleration near overhangs right", "[OverhangRamp]")
{
    // Three plates; a Bambu printer that skips one drops its blocks (M624 ... M625) whole, M204 lines included.
    Print              print;
    Model              model;
    DynamicPrintConfig config = plate_config({ { "gcode_flavor", "marlin" }, { "gcode_label_objects", "1" }, { "exclude_object", "1" },
                                               { "overhang_ramp_acceleration", "2000" }, { "printable_area", "0x0,200x0,200x200,0x200" } });
    for (int i = 0; i < 3; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "plate_" + std::to_string(i + 1);
        object->add_volume(counterbore_plate());
        object->add_instance()->set_offset(Vec3d(100., 40. + 40. * i, 0.));
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = true;
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.validate();
    print.set_status_silent();
    const std::string gcode    = Test::gcode(print);
    const auto        plate_of = [](const Move &m) { return m.y1 < 60. ? 0 : m.y1 < 100. ? 1 : 2; };
    // The outer walls of the plates that are left.
    const auto walls = [&gcode, &plate_of](int skipped) {
        std::istringstream in(gcode);
        std::string        line, left, block;
        bool               in_block = false;
        while (std::getline(in, line)) {
            in_block |= line.rfind("M624", 0) == 0;
            (in_block ? block : left) += line + "\n";
            if (in_block && line.rfind("M625", 0) == 0) {
                bool keep = true;
                for (const Move &m : read_moves(block))
                    keep &= !m.extrudes() || plate_of(m) != skipped;
                // The comments stay: a line type may be named in the block that is dropped.
                std::istringstream lines(block);
                while (std::getline(lines, line))
                    if (keep || line.rfind(";", 0) == 0)
                        left += line + "\n";
                block.clear();
                in_block = false;
            }
        }
        std::vector<Move> out;
        for (const std::vector<Move> &wall : outer_walls(read_moves(left)))
            for (const Move &m : wall)
                if (plate_of(m) != skipped)
                    out.push_back(m);
        return out;
    };
    const std::vector<Move> full = walls(-1);
    REQUIRE(full.size() > 1000);
    REQUIRE(gcode.find("\nM625") != std::string::npos);
    CHECK(std::count_if(full.begin(), full.end(), [](const Move &m) { return m.acc == RAMP_ACC; }) > 300);
    for (int skipped = 0; skipped < 3; ++skipped) {
        INFO("skipping plate " << skipped + 1);
        const std::vector<Move> left = walls(skipped);
        std::vector<Move>       expected;
        for (const Move &m : full)
            if (plate_of(m) != skipped)
                expected.push_back(m);
        REQUIRE(left.size() == expected.size());
        size_t wrong = 0;
        for (size_t i = 0; i < left.size(); ++i)
            wrong += left[i].acc != expected[i].acc || std::abs(left[i].x1 - expected[i].x1) > 1e-3;
        CHECK(wrong == 0);
    }
}
