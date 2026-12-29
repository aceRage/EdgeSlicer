// EDGE: Calibration > First layer (FirstLayerTest) on real sliced G-code with shipped presets. The head's way is replayed
// move by move: no square prints or is crossed below its height, the nozzle goes straight up, level and straight down between
// two squares, the highest row prints first, and nothing of the test is left once the last square is done.
#include <catch2/catch.hpp>

#include "libslic3r/Exception.hpp"
#include "libslic3r/FirstLayerTest.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/calib.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::Contains;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

struct Machine
{
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament; // nullptr: the default filament
    int         filaments; // the test prints with the last one
};

const Machine X1C{ "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", 1 };
const Machine A1M{ "BBL", "Bambu Lab A1 mini 0.4 nozzle", "0.20mm Standard @BBL A1M", "Bambu PLA Basic @BBL A1M", 1 };
const Machine H2D{ "BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", 2 };
const Machine VORON{ "Voron", "Voron 2.4 300 0.4 nozzle", "0.20mm Standard @Voron", nullptr, 1 };
const Machine U1{ "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle", 1 };

const char *END_MARK      = "; FL_TEST_MACHINE_END";
const char *TEMPLATE_MARK = "; FL_TEST_TEMPLATE_";

DynamicPrintConfig machine_config(const Machine &m)
{
    PresetBundle &bundle = vendor_bundle(m.vendor);
    REQUIRE(bundle.printers.select_preset_by_name(m.printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(m.process, true));
    std::string filament = m.filament == nullptr ? bundle.filaments.get_selected_preset_name() : m.filament;
    REQUIRE(bundle.filaments.select_preset_by_name(filament, true));
    bundle.filament_presets = { filament };
    if (m.filaments > 1) {
        bundle.set_num_filaments(m.filaments, std::vector<std::string>(size_t(m.filaments), "#E01919"));
        bundle.filament_presets = std::vector<std::string>(size_t(m.filaments), filament);
    }
    DynamicPrintConfig config = bundle.full_config_secure();
    if (m.filaments > 1)
        config.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" } });
    bundle.set_num_filaments(1);
    bundle.filament_presets = { filament };
    apply_first_layer_test_process(config);
    config.option<ConfigOptionString>("machine_end_gcode", true)->value.insert(0, std::string(END_MARK) + "\n");
    for (const char *key : { "time_lapse_gcode", "layer_change_gcode", "before_layer_change_gcode" })
        if (auto *option = config.option<ConfigOptionString>(key); option != nullptr && !option->value.empty())
            option->value = std::string(TEMPLATE_MARK) + "BEGIN\n" + option->value + "\n" + TEMPLATE_MARK + "END";
    return config;
}

struct TestPrint
{
    FirstLayerTest       test;
    FirstLayerTestLayout layout;
    Model                model;
    Print                print;
    double               z_sum = 0.;
    size_t               slot  = 0;
};

using Edit = std::function<void(TestPrint &, Calib_Params &)>;

// The test on this printer's bed: rows by columns as asked for.
std::string slice(TestPrint &p, const Machine &m, DynamicPrintConfig &config, const FirstLayerTestRange &z, const FirstLayerTestRange &flows,
                  InfillPattern pattern = ipMonotonic, const Edit &edit = {})
{
    p.slot = size_t(m.filaments - 1);
    FirstLayerTestSetup setup;
    setup.layer_height      = config.opt_float("initial_layer_print_height");
    setup.nozzle_diameter   = config.option<ConfigOptionFloats>("nozzle_diameter")->get_at(0);
    setup.z_offset          = config.opt_float("z_offset");
    setup.filament_z_offset = config.option<ConfigOptionFloats>("filament_z_offset")->get_at(p.slot);
    p.z_sum                 = setup.z_sum();
    p.test                  = plan_first_layer_test(setup, z, flows, pattern, m.filaments);
    REQUIRE(p.test.valid());
    p.layout = first_layer_test_layout(p.test, config.option<ConfigOptionPoints>("printable_area")->values);
    REQUIRE(p.layout.fits());
    make_first_layer_test(p.model, p.test, p.layout);
    Calib_Params params = first_layer_test_calib_params(p.test);
    if (edit)
        edit(p, params);
    p.print.is_BBL_printer() = std::string(m.vendor) == "BBL";
    p.print.apply(p.model, config);
    p.print.set_status_silent();
    p.print.set_calib_params(params);
    p.print.validate();
    return gcode(p.print);
}

struct Move
{
    Vec3d  from, to;
    double e      = 0.; // pushed
    double length = 0.; // in XY, along the arc
    bool   arc    = false;
    bool   custom = false; // of a printer's own layer change or timelapse G-code
    int    layer  = -1;
    std::string role;
    std::string line;

    bool moves_xy() const { return (to - from).head<2>().norm() > 1e-4; }
    bool moves_z() const { return std::abs(to.z() - from.z()) > 1e-6; }
    bool prints() const { return e > 0. && moves_xy(); }
};

struct Replay
{
    std::vector<Move>        moves;          // from the first layer change to the machine end G-code
    std::vector<std::string> other_commands; // same part, but the printer's own templates
    double                   end_z = 0.;
    bool                     ended = false;
};

double word(const std::string &line, char axis, double missing)
{
    const std::string code = line.substr(0, line.find(';'));
    for (size_t i = 1; i < code.size(); ++i)
        if (code[i] == axis && code[i - 1] == ' ')
            return std::atof(code.c_str() + i + 1);
    return missing;
}

Replay replay(const std::string &gcode)
{
    Replay             out;
    const double       nan = std::numeric_limits<double>::quiet_NaN();
    Vec3d              pos(-1000., -1000., 0.);
    double             e = 0.;
    bool               relative_e = false, relative_xyz = false, custom = false;
    int                layer = -1;
    std::string        role;
    std::istringstream in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(END_MARK, 0) == 0) {
            out.ended = true;
            break;
        }
        if (line.rfind(TEMPLATE_MARK, 0) == 0)
            custom = line.find("BEGIN") != std::string::npos;
        else if (line.rfind(";LAYER_CHANGE", 0) == 0 || line.rfind("; CHANGE_LAYER", 0) == 0)
            ++layer;
        else if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.rfind("; FEATURE: ", 0) == 0)
            role = line.substr(11);
        if (line.empty() || line[0] == ';')
            continue;
        const std::string cmd = line.substr(0, line.find_first_of(" ;"));
        if (cmd == "M82") relative_e = false;
        else if (cmd == "M83") relative_e = true;
        else if (cmd == "G90") relative_xyz = false;
        else if (cmd == "G91") relative_xyz = true;
        else if (cmd == "G92") e = word(line, 'E', e);
        if (cmd != "G0" && cmd != "G1" && cmd != "G2" && cmd != "G3") {
            if (layer >= 0 && !custom)
                out.other_commands.push_back(line);
            continue;
        }
        Move move;
        move.from = move.to = pos;
        for (int axis = 0; axis < 3; ++axis)
            if (const double v = word(line, "XYZ"[axis], nan); !std::isnan(v))
                move.to[axis] = relative_xyz ? pos[axis] + v : v;
        if (const double v = word(line, 'E', nan); !std::isnan(v)) {
            move.e = relative_e ? v : v - e;
            e      = relative_e ? e : v;
        }
        move.length = (move.to - move.from).head<2>().norm();
        move.arc    = cmd == "G2" || cmd == "G3";
        if (move.arc) {
            const Vec2d center = pos.head<2>() + Vec2d(word(line, 'I', 0.), word(line, 'J', 0.));
            const Vec2d a = pos.head<2>() - center, b = move.to.head<2>() - center;
            double      angle = std::atan2(a.x() * b.y() - a.y() * b.x(), a.dot(b));
            if (cmd == "G2")
                angle = -angle;
            if (angle <= 1e-9)
                angle += 2. * M_PI;
            move.length = angle * a.norm();
        }
        move.custom = custom;
        move.layer  = layer;
        move.role   = role;
        move.line   = line;
        pos         = move.to;
        if (layer >= 0)
            out.moves.push_back(std::move(move));
    }
    out.end_z = pos.z();
    return out;
}

// What a place on the plate belongs to: a square (row x columns + column), a strip, or nothing.
constexpr int FLOW_STRIP = -1, Z_STRIP = -2, OUTSIDE = -3;

struct Plate
{
    const TestPrint &p;
    Vec2d            shift = Vec2d::Zero(); // G-code minus plate coordinates (the nozzle's offset)

    int at(const Vec3d &pos, double margin = 0.6) const
    {
        const Vec2d  q     = Vec2d(pos.head<2>()) - shift;
        const auto   in    = [&q, margin](const Vec2d &corner, const Vec2d &size) {
            return q.x() > corner.x() - margin && q.y() > corner.y() - margin && q.x() < corner.x() + size.x() + margin &&
                   q.y() < corner.y() + size.y() + margin;
        };
        const double pitch = p.layout.square + first_layer_test_gap;
        for (int row = 0; row < p.test.rows(); ++row)
            for (int column = 0; column < p.test.columns(); ++column)
                if (in(p.layout.square_corner(row, column, p.test.rows()), Vec2d(p.layout.square, p.layout.square)))
                    return row * p.test.columns() + column;
        const Vec2d grid(p.test.columns() * pitch, p.test.rows() * pitch);
        if (in(p.layout.origin + Vec2d(p.layout.strip_x + first_layer_test_gap, grid.y()), Vec2d(grid.x(), p.layout.strip_y)))
            return FLOW_STRIP;
        if (in(p.layout.origin, Vec2d(p.layout.strip_x, grid.y())))
            return Z_STRIP;
        return OUTSIDE;
    }
    double dz(int place) const { return place < 0 ? 0. : p.test.z_offsets[size_t(place / p.test.columns())]; }
};

Plate plate_of(const TestPrint &p, const Replay &r)
{
    BoundingBoxf printed;
    for (const Move &move : r.moves)
        if (move.prints() && !move.custom && move.layer == 0)
            printed.merge(Vec2d(move.to.head<2>()));
    Plate plate{ p };
    plate.shift = printed.center() - (p.layout.origin + 0.5 * p.layout.size);
    CHECK(plate.shift.norm() < 0.5 + 30.); // a nozzle offset at the most
    return plate;
}

double highest(const TestPrint &p) { return p.test.z_offsets.front(); }
double lowest(const TestPrint &p) { return p.test.z_offsets.back(); }

// Everything the printer does between the first strip and the end G-code. `skipped`: an object the printer skips.
void check_moves(const TestPrint &p, const Replay &r, const Plate &plate, double z_hop, int skipped = OUTSIDE)
{
    const double h       = p.test.layer_height;
    const double nominal = h + p.z_sum;
    const double floor   = nominal + std::min(0., lowest(p));
    const double safe    = first_layer_test_safe_z(h, p.z_sum, highest(p), z_hop);
    REQUIRE(r.ended);
    REQUIRE(floor >= 0.08 - 1e-6);

    size_t errors = 0;
    auto   fail   = [&errors](const Move &move, const std::string &why) {
        if (++errors <= 5)
            UNSCOPED_INFO(why << ": " << move.line << " from " << move.from.transpose() << " in layer " << move.layer);
    };

    std::vector<int> visited; // the places in the order they print
    const int        first = skipped == FLOW_STRIP ? Z_STRIP : FLOW_STRIP;
    size_t           last_of_first = 0;
    for (size_t i = 0; i < r.moves.size(); ++i) {
        const Move &move = r.moves[i];
        if (move.custom || !move.prints() || move.layer != 0)
            continue;
        const int place = plate.at(move.to);
        if (place == OUTSIDE || place != plate.at(move.from))
            fail(move, "prints outside the test's objects");
        if (visited.empty() || visited.back() != place)
            visited.push_back(place);
        if (visited.size() == 1)
            last_of_first = i;
        // Every line of a place at the place's own height.
        if (std::abs(move.to.z() - nominal - plate.dz(place)) > 5e-4 || move.moves_z())
            fail(move, "prints at the wrong height");
    }

    // Strips, then the rows from the highest down, low flow to high flow, each once.
    std::vector<int> expected;
    for (int place : { FLOW_STRIP, Z_STRIP })
        if (place != skipped)
            expected.push_back(place);
    for (int place = 0; place < p.test.rows() * p.test.columns(); ++place)
        if (place != skipped)
            expected.push_back(place);
    CHECK(visited == expected);
    REQUIRE_FALSE(visited.empty());
    CHECK(visited.front() == first);

    bool started = false; // the first line was printed
    bool upper = false; // the first strip's second layer was reached
    bool left  = true;  // since the last line of a place: nothing but up yet
    for (size_t i = 0; i < r.moves.size(); ++i) {
        const Move &move = r.moves[i];
        // Up to the first line the head may still be where the start G-code left it (a purge line, or a macro that
        // names no height), as before any print. It never goes down below the floor, not even then.
        started |= move.prints();
        if (move.to.z() < floor - 5e-4 && (started || move.moves_z()))
            fail(move, "below the floor");
        if (i <= last_of_first)
            continue;
        if (move.custom) {
            // The printer's own G-code (a photo, a layer change) stays above everything printed.
            if (move.moves_xy() && std::min(move.from.z(), move.to.z()) < nominal + highest(p) + 0.1)
                fail(move, "the printer's own G-code travels in the squares");
            continue;
        }
        if (upper) {
            if (move.to.z() < nominal + highest(p))
                fail(move, "the layers above come down to the squares");
            continue;
        }
        if (move.moves_xy() && move.moves_z())
            fail(move, "moves in XY and Z at once");
        const int from = plate.at(move.from), to = plate.at(move.to);
        if (move.moves_xy() && (from != to || from == OUTSIDE) && std::min(move.from.z(), move.to.z()) < safe - 5e-4)
            fail(move, "travels between two objects below the safe height");
        if (move.moves_xy() && from == to && move.to.z() < nominal + plate.dz(to) - 5e-4)
            fail(move, "moves below its own square's height");
        if (move.prints()) {
            left  = false;
            upper = move.layer > 0;
        } else if (!left && move.moves_z()) {
            if (move.to.z() < move.from.z())
                fail(move, "goes down after a line");
            left = true;
        }
    }
    CHECK(errors == 0);

    // The end G-code starts above the print, as after any other.
    CHECK(r.end_z >= nominal + highest(p));
    // Nothing that stays in the printer.
    for (const std::string &line : r.other_commands) {
        const std::string code = line.substr(0, line.find(';'));
        const bool        zero = code.rfind("G92", 0) == 0 && code.find('Z') != std::string::npos;
        if (zero || code.rfind("M290", 0) == 0 || code.rfind("M851", 0) == 0 || code.rfind("G29.1", 0) == 0 ||
            code.find("GCODE_OFFSET") != std::string::npos)
            FAIL_CHECK("offset command: " << line);
    }
}

// Plastic per mm of bottom surface, of each column.
std::map<int, double> bottom_flow(const TestPrint &p, const Replay &r, const Plate &plate)
{
    std::map<int, std::pair<double, double>> sums;
    for (const Move &move : r.moves)
        if (move.layer == 0 && !move.custom && move.prints() && move.role == "Bottom surface")
            if (const int place = plate.at(move.to); place >= 0) {
                sums[place % p.test.columns()].first += move.e;
                sums[place % p.test.columns()].second += move.length;
            }
    std::map<int, double> out;
    for (const auto &[column, sum] : sums)
        out[column] = sum.first / sum.second;
    return out;
}

// The G-code a printer runs when it skips the n-th labeled object (all its blocks).
std::string without_object(const std::string &gcode, const std::string &label)
{
    std::istringstream in(gcode);
    std::ostringstream out;
    bool               skip = false;
    for (std::string line; std::getline(in, line);) {
        const bool start = line.rfind("; start printing object, unique label id:", 0) == 0 || line.rfind("EXCLUDE_OBJECT_START", 0) == 0;
        const bool stop  = line.rfind("; stop printing object, unique label id:", 0) == 0 || line.rfind("EXCLUDE_OBJECT_END", 0) == 0;
        const bool mine  = line.find(label) != std::string::npos;
        if (start && mine)
            skip = true;
        if (!skip)
            out << line << '\n';
        if (stop && mine)
            skip = false;
    }
    return out.str();
}

std::vector<std::string> labels_in_order(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const bool bambu = line.rfind("; start printing object, unique label id:", 0) == 0;
        if (!bambu && line.rfind("EXCLUDE_OBJECT_START", 0) != 0)
            continue;
        const std::string label = line.substr(line.rfind(bambu ? ':' : '=') + 1);
        if (std::find(out.begin(), out.end(), label) == out.end())
            out.push_back(label);
    }
    return out;
}

void set_hop(DynamicPrintConfig &config, double hop, ZHopType type)
{
    for (const char *key : { "z_hop", "filament_z_hop" })
        if (ConfigOption *option = config.option(key); option != nullptr)
            for (double &v : static_cast<ConfigOptionFloats *>(option)->values)
                v = hop;
    for (const char *key : { "z_hop_types", "filament_z_hop_types" })
        if (auto *option = dynamic_cast<ConfigOptionInts *>(config.option(key)); option != nullptr)
            for (int &v : option->values)
                v = int(type);
}

const FirstLayerTestRange TWO_ROWS{ -0.04, 0.04, 0.08 };
const FirstLayerTestRange TWO_FLOWS{ 0.9, 1.1, 0.2 };

} // namespace

TEST_CASE("First layer test: heights, travels and order on a real print", "[FirstLayerTest]")
{
    DynamicPrintConfig config = machine_config(X1C);
    TestPrint          p;
    const std::string  text  = slice(p, X1C, config, { -0.04, 0.04, 0.04 }, TWO_FLOWS);
    const Replay       r     = replay(text);
    const Plate        plate = plate_of(p, r);
    check_moves(p, r, plate, 0.4);
    CHECK(p.print.objects().size() == 8);
}

TEST_CASE("First layer test: every printer, z hop, E mode and arc setting", "[FirstLayerTest][slow]")
{
    struct Hop { const char *name; double height; ZHopType type; };
    const Hop hops[] = { { "off", 0., zhtNormal }, { "auto", 0.4, zhtAuto }, { "normal", 0.4, zhtNormal }, { "slope", 0.4, zhtSlope }, { "spiral", 0.4, zhtSpiral } };
    int       n = 0;
    for (const Machine *m : { &X1C, &A1M, &H2D, &VORON, &U1 })
        for (const Hop &hop : hops)
            for (bool relative_e : { true, false })
                for (bool arcs : { false, true }) {
                    // Bambu's firmware takes relative E only; the slicer refuses the other.
                    if (!relative_e && std::string(m->vendor) == "BBL")
                        continue;
                    INFO(m->printer << ", z hop " << hop.name << ", relative E " << relative_e << ", arcs " << arcs);
                    DynamicPrintConfig config = machine_config(*m);
                    set_hop(config, hop.height, hop.type);
                    config.set_deserialize_strict({ { "use_relative_e_distances", relative_e ? "1" : "0" }, { "enable_arc_fitting", arcs ? "1" : "0" } });
                    if (!relative_e)
                        config.set_deserialize_strict({ { "before_layer_change_gcode", "" }, { "layer_change_gcode", "" } });
                    // Every pattern once in a while: Hilbert skips retractions on the first layer, spirals are arcs.
                    const InfillPattern pattern = std::array<InfillPattern, 4>{ ipMonotonic, ipHilbertCurve, ipArchimedeanChords, ipConcentric }[size_t(n++ % 4)];
                    TestPrint         p;
                    const std::string text  = slice(p, *m, config, TWO_ROWS, TWO_FLOWS, pattern);
                    const Replay      r     = replay(text);
                    const Plate       plate = plate_of(p, r);
                    check_moves(p, r, plate, hop.height);
                    const std::map<int, double> flow = bottom_flow(p, r, plate);
                    CHECK(flow.size() == 2);
                    if (flow.size() == 2)
                        CHECK_THAT(flow.at(1) / flow.at(0), WithinRel(1.1 / 0.9, 0.015));
                }
}

TEST_CASE("First layer test: printer and filament Z offsets", "[FirstLayerTest][slow]")
{
    struct Offsets { double printer, filament; };
    for (const Machine *m : { &X1C, &H2D, &U1 })
        for (const Offsets &o : { Offsets{ -0.05, 0. }, Offsets{ 0., -0.05 }, Offsets{ -0.03, -0.03 }, Offsets{ 0.06, -0.03 }, Offsets{ 0.05, 0.04 } }) {
            INFO(m->printer << ", printer " << o.printer << ", filament " << o.filament);
            DynamicPrintConfig config = machine_config(*m);
            config.option<ConfigOptionFloat>("z_offset", true)->value = o.printer;
            // Only the filament of the test: another one's offset must not count.
            std::vector<double> &filament = config.option<ConfigOptionFloats>("filament_z_offset", true)->values;
            filament.assign(size_t(m->filaments), 0.2);
            filament.back() = o.filament;
            set_hop(config, 0., zhtNormal);
            TestPrint    p;
            const Replay r = replay(slice(p, *m, config, TWO_ROWS, TWO_FLOWS));
            CHECK_THAT(p.z_sum, WithinAbs(o.printer + o.filament, 1e-9));
            check_moves(p, r, plate_of(p, r), 0.);
        }
}

TEST_CASE("First layer test: the flow of each column", "[FirstLayerTest]")
{
    DynamicPrintConfig config = machine_config(U1);
    config.set_deserialize_strict({ { "enable_arc_fitting", "0" } });
    TestPrint                   p;
    const Replay                r    = replay(slice(p, U1, config, { 0., 0., 0.02 }, { 0.8, 1.2, 0.1 }));
    const std::map<int, double> flow = bottom_flow(p, r, plate_of(p, r));
    REQUIRE(flow.size() == 5);
    for (int column = 0; column < 5; ++column)
        CHECK_THAT(flow.at(column) / flow.at(2), WithinRel(p.test.flows[size_t(column)], 0.01));
}

TEST_CASE("First layer test: the way to the first line is that of any print", "[FirstLayerTest][slow]")
{
    // What check_moves() leaves out before the first line is the printer's own start: the same moves without the test.
    const auto approach = [](const std::string &text) {
        std::vector<std::string> lines;
        const Replay             r = replay(text);
        for (const Move &move : r.moves) {
            if (move.prints())
                return lines;
            lines.push_back(move.line);
        }
        lines.clear();
        return lines;
    };
    const std::pair<double, ZHopType> hops[] = { { 0., zhtNormal }, { 0.4, zhtAuto }, { 0.4, zhtNormal }, { 0.4, zhtSlope }, { 0.4, zhtSpiral } };
    for (const Machine *m : { &X1C, &A1M, &H2D, &VORON, &U1 })
        for (const auto &[hop, type] : hops) {
            INFO(m->printer << ", z hop " << hop << ", type " << int(type));
            DynamicPrintConfig config = machine_config(*m);
            set_hop(config, hop, type);
            TestPrint                      with, without;
            const std::vector<std::string> test  = approach(slice(with, *m, config, TWO_ROWS, TWO_FLOWS));
            const std::vector<std::string> plain = approach(
                slice(without, *m, config, TWO_ROWS, TWO_FLOWS, ipMonotonic, [](TestPrint &, Calib_Params &params) { params = Calib_Params(); }));
            CHECK_FALSE(test.empty());
            CHECK(test == plain);
        }
}

TEST_CASE("First layer test: any square can be skipped on the printer", "[FirstLayerTest][slow]")
{
    for (const Machine *m : { &X1C, &VORON }) {
        DynamicPrintConfig config = machine_config(*m);
        set_hop(config, 0., zhtNormal);
        config.set_deserialize_strict({ { "exclude_object", "1" } });
        TestPrint         p;
        const std::string text  = slice(p, *m, config, TWO_ROWS, TWO_FLOWS);
        const Plate       plate = plate_of(p, replay(text));
        const std::vector<std::string> labels = labels_in_order(text);
        REQUIRE(labels.size() == 6); // two strips, four squares, in printing order
        for (int i = 0; i < 6; ++i) {
            const int place = i == 0 ? FLOW_STRIP : i == 1 ? Z_STRIP : i - 2;
            INFO(m->printer << ", without " << labels[size_t(i)]);
            check_moves(p, replay(without_object(text, labels[size_t(i)])), plate, 0., place);
        }
    }
}

TEST_CASE("First layer test: a plate or a value that is not the test's is refused", "[FirstLayerTest]")
{
    const auto throws = [](const char *message, const Edit &edit, const std::vector<std::pair<std::string, std::string>> &settings = {}) {
        DynamicPrintConfig config = machine_config(U1);
        TestPrint          p;
        const Edit         and_settings = [&](TestPrint &t, Calib_Params &params) {
            for (const auto &[key, value] : settings)
                config.set_deserialize_strict(key, value);
            if (edit)
                edit(t, params);
        };
        INFO(message);
        CHECK_THROWS_WITH(slice(p, U1, config, TWO_ROWS, TWO_FLOWS, ipMonotonic, and_settings), Contains(message));
    };
    SECTION("an offset past the limit") {
        throws("has a Z offset of", [](TestPrint &, Calib_Params &params) { params.first_layer_test_z_offsets.back() = -0.08; });
        throws("has a Z offset of", [](TestPrint &, Calib_Params &params) { params.first_layer_test_z_offsets.front() = 0.14; });
        throws("has no Z offset", [](TestPrint &, Calib_Params &params) { params.first_layer_test_z_offsets.pop_back(); });
    }
    SECTION("an offset past the limit of the presets as they are now") {
        throws("has a Z offset of", {}, { { "z_offset", "-0.15" } });
        throws("has a Z offset of", {}, { { "filament_z_offset", "-0.15" } });
        throws("has a Z offset of", [](TestPrint &p, Calib_Params &) {
            p.model.objects.back()->config.set_key_value("bottom_solid_infill_flow_ratio", new ConfigOptionFloat(1.3));
        });
    }
    SECTION("another first layer height") { throws("The first layer height changed", {}, { { "initial_layer_print_height", "0.18" } }); }
    SECTION("by object") { throws("cannot print by object", {}, { { "print_sequence", "by object" } }); }
    SECTION("a raft") {
        throws("on a raft", [](TestPrint &p, Calib_Params &) {
            for (ModelObject *object : p.model.objects)
                object->config.set_key_value("raft_layers", new ConfigOptionInt(2));
        });
    }
    SECTION("a square of two layers") {
        throws("not one layer high", [](TestPrint &p, Calib_Params &) {
            p.model.objects.back()->instances.front()->set_scaling_factor(Vec3d(1., 1., 2.));
            p.model.objects.back()->ensure_on_bed();
        });
    }
    SECTION("rows out of order") {
        throws("from the highest to the lowest", [](TestPrint &p, Calib_Params &) { std::swap(p.model.objects[2], p.model.objects.back()); });
    }
    SECTION("a square before the strips") {
        throws("must print first", [](TestPrint &p, Calib_Params &) { std::swap(p.model.objects[0], p.model.objects[2]); });
    }
}

TEST_CASE("First layer test: prints flat once the test is no longer active", "[FirstLayerTest]")
{
    DynamicPrintConfig config = machine_config(U1);
    TestPrint          p;
    const Replay       r = replay(slice(p, U1, config, TWO_ROWS, TWO_FLOWS, ipMonotonic, [](TestPrint &, Calib_Params &params) { params = Calib_Params(); }));
    std::set<long>     heights;
    for (const Move &move : r.moves)
        if (move.layer == 0 && move.prints())
            heights.insert(std::lround(move.to.z() * 1000.));
    CHECK(heights == std::set<long>{ std::lround(p.test.layer_height * 1000.) });
    bool warned = false;
    for (const PrintStateBase::Warning &warning : p.print.step_state_with_warnings(psGCodeExport).warnings)
        warned |= warning.current && warning.message_id == PrintStateBase::SlicingFirstLayerTestInactive;
    CHECK(warned);
}
