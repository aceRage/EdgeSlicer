// A Bambu printer skips an object by dropping every line of its label blocks (M624 ... M625). On a plate printed by
// layer with several filaments and no prime tower the tool change follows the last object of the outgoing filament: it
// must not sit in that object's block, or skipping the object prints the rest with the wrong filament.
//
// The tests slice three parts, then run the G-code as a printer would, once complete and once per part with that
// part's blocks dropped. Every extrusion that is left must be the one of the complete print: same tool, same start and
// end, same Z, with the filament primed exactly (nothing still retracted, nothing primed twice).
// The skipping is simulated, it was not tried on a printer.

#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

struct Options
{
    bool        shared_nozzle = true;  // single_extruder_multi_material, as the X1C / A1 / P2S
    bool        relative_e    = true;
    double      z_hop         = 0.4;
    bool        wipe          = true;
    bool        layer_retract = false; // retract_when_changing_layer, on in Bambu's profiles
    bool        tower         = false;
    bool        by_object     = false;
    bool        bambu         = true;
};

const char *const PART_NAMES[] = { "part_1", "part_2", "part_3" };

// Three 10 x 10 x 1 mm parts in a row, part i on the 1-based filament filaments[i]. The change G-code ends as Bambu's do:
// the head left 3 mm above the print, somewhere else, the T command inside M620 / M621.
std::string slice_parts(const std::vector<int> &filaments, const Options &o)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values          = { 1.75, 1.75 };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values            = { 0.4, 0.4 };
    config.option<ConfigOptionStrings>("filament_colour")->values           = { "#FF0000", "#00FF00" };
    config.option<ConfigOptionFloats>("retraction_length")->values          = { 0.8, 0.8 };
    config.option<ConfigOptionFloats>("retract_length_toolchange")->values  = { 2., 2. };
    config.option<ConfigOptionFloats>("retract_restart_extra")->values      = { 0., 0. };
    config.option<ConfigOptionFloats>("retract_restart_extra_toolchange")->values = { 0., 0. };
    config.option<ConfigOptionFloats>("z_hop")->values                      = { o.z_hop, o.z_hop };
    config.option<ConfigOptionBools>("wipe")->values                        = { (unsigned char) o.wipe, (unsigned char) o.wipe };
    config.option<ConfigOptionBools>("retract_when_changing_layer")->values = { (unsigned char) o.layer_retract, (unsigned char) o.layer_retract };
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = o.shared_nozzle;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = o.tower;
    config.set_deserialize_strict({
        { "printable_area",             "0x0,200x0,200x200,0x200" },
        { "gcode_flavor",               "marlin2" },
        { "use_relative_e_distances",   o.relative_e ? "1" : "0" },
        { "gcode_label_objects",        "1" },
        { "exclude_object",             "1" },
        { "enable_arc_fitting",         "0" },
        { "skirt_loops",                0 },
        { "brim_type",                  "no_brim" },
        { "enable_support",             "0" },
        { "machine_start_gcode",        "" },
        { "layer_change_gcode",         "" },
        { "before_layer_change_gcode",  o.relative_e ? "G92 E0" : "" },
        { "change_filament_gcode",      "M620 S[next_extruder]A\nG1 Z{max_layer_z + 3.0} F1200\nG1 X150 Y190 F12000\n"
                                        "T[next_extruder]\nM621 S[next_extruder]A" },
        { "layer_height",               "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "print_sequence",             o.by_object ? "by object" : "by layer" },
    });
    if (o.tower) {
        config.option<ConfigOptionFloats>("wipe_tower_x")->values    = { 150. };
        config.option<ConfigOptionFloats>("wipe_tower_y")->values    = { 150. };
        config.option<ConfigOptionFloat>("prime_tower_width")->value = 20.;
    }

    Print print;
    Model model;
    for (size_t i = 0; i < filaments.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = PART_NAMES[i];
        object->add_volume(make_cube(10., 10., 1.));
        object->add_instance()->set_offset(Vec3d(30. + 40. * double(i), 60., 0.));
        object->volumes.front()->config.set("extruder", filaments[i]);
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = o.bambu;
    print.apply(model, config);
    print.is_BBL_printer() = o.bambu;
    print.validate();
    print.set_status_silent();
    return Slic3r::Test::gcode(print);
}

struct Line
{
    std::string text;  // without the comment
    std::string block; // the part whose M624 ... M625 block holds the line, or ""
    std::string part;  // the part being printed ("; printing object"), or ""
};

std::vector<Line> read_lines(const std::string &gcode)
{
    std::vector<Line>  out;
    std::istringstream in(gcode);
    std::string        line, block, part, last_part;
    while (std::getline(in, line)) {
        if (line.rfind("; printing object ", 0) == 0)
            part = last_part = line.substr(18, line.find(' ', 18) - 18);
        else if (line.rfind("; stop printing object ", 0) == 0)
            part.clear();
        std::string code = line.substr(0, line.find(';'));
        while (!code.empty() && (code.back() == ' ' || code.back() == '\r'))
            code.pop_back();
        if (code.empty())
            continue;
        if (code.rfind("M624", 0) == 0)
            block = last_part;
        out.push_back({ code, block, part });
        if (code.rfind("M625", 0) == 0)
            block.clear();
    }
    return out;
}

bool is_tool_change_line(const std::string &code)
{
    return code.rfind("M620", 0) == 0 || code.rfind("M621", 0) == 0 ||
           (code.size() > 1 && code[0] == 'T' && std::isdigit((unsigned char) code[1]));
}

struct Extrusion
{
    std::string part;
    int         tool;
    double      x0, y0, x1, y1, z, e;
    double      still_retracted; // mm of filament not primed when the line starts (< 0: primed too much)
};

// Runs the lines, those of `skipped`'s blocks dropped, and lists the extrusions. The retraction is followed per filament,
// or for the one nozzle every filament shares.
std::vector<Extrusion> run(const std::vector<Line> &lines, const std::string &skipped, const Options &o)
{
    std::vector<Extrusion> out;
    std::map<int, double>  retracted;
    double                 x = 0., y = 0., z = 0., e = 0.;
    int                    tool = 0;
    for (const Line &l : lines) {
        if (!skipped.empty() && l.block == skipped)
            continue;
        if (l.text[0] == 'T' && is_tool_change_line(l.text)) {
            tool = std::atoi(l.text.c_str() + 1);
            continue;
        }
        const bool g92  = l.text.rfind("G92", 0) == 0;
        const bool move = l.text.rfind("G0 ", 0) == 0 || l.text.rfind("G1 ", 0) == 0 || l.text.rfind("G2 ", 0) == 0 ||
                          l.text.rfind("G3 ", 0) == 0;
        if (!g92 && !move)
            continue;
        std::istringstream words(l.text);
        std::string        w;
        double             nx = x, ny = y, nz = z, ne = o.relative_e ? 0. : e;
        while (words >> w) {
            const double v = std::atof(w.c_str() + 1);
            switch (w[0]) {
            case 'X': nx = v; break;
            case 'Y': ny = v; break;
            case 'Z': nz = v; break;
            case 'E': ne = v; break;
            default: break;
            }
        }
        if (g92) {
            e = ne;
            continue;
        }
        const double de    = o.relative_e ? ne : ne - e;
        double      &depth = retracted[o.shared_nozzle ? 0 : tool];
        if (de > 0. && (nx != x || ny != y))
            out.push_back({ l.part, tool, x, y, nx, ny, nz, de, depth });
        else
            depth -= de;
        x = nx;
        y = ny;
        z = nz;
        if (!o.relative_e)
            e = ne;
    }
    return out;
}

// The complete print and the print without each part in turn.
void check_skipping(const std::string &gcode, const std::vector<int> &filaments, const Options &o)
{
    const std::vector<Line>      lines = read_lines(gcode);
    const std::vector<Extrusion> full  = run(lines, "", o);
    REQUIRE(!full.empty());
    REQUIRE(std::count_if(lines.begin(), lines.end(), [](const Line &l) { return l.text.rfind("M624", 0) == 0; }) >= 3);
    REQUIRE(std::count_if(lines.begin(), lines.end(), [](const Line &l) { return l.text.rfind("M620", 0) == 0; }) >= 4);

    size_t in_block = 0;
    for (const Line &l : lines)
        if (is_tool_change_line(l.text) && !l.block.empty())
            ++in_block;
    CHECK(in_block == 0);

    for (size_t s = 0; s <= filaments.size(); ++s) {
        const std::string skipped = s == 0 ? std::string() : PART_NAMES[s - 1];
        INFO("skipping '" << skipped << "'");
        const std::vector<Extrusion> left = run(lines, skipped, o);
        std::vector<Extrusion>       expected;
        std::copy_if(full.begin(), full.end(), std::back_inserter(expected), [&](const Extrusion &x) { return x.part != skipped || skipped.empty(); });
        REQUIRE(left.size() == expected.size());

        size_t wrong_tool = 0, wrong_place = 0, wrong_z = 0;
        double most_missing = 0., most_extra = 0.;
        for (size_t i = 0; i < left.size(); ++i) {
            const Extrusion &a = left[i], &b = expected[i];
            const auto       part = std::find(std::begin(PART_NAMES), std::end(PART_NAMES), a.part);
            if (part == std::end(PART_NAMES) || a.tool != filaments[size_t(part - std::begin(PART_NAMES))] - 1)
                ++wrong_tool;
            if (std::hypot(a.x0 - b.x0, a.y0 - b.y0) > 1e-3 || std::hypot(a.x1 - b.x1, a.y1 - b.y1) > 1e-3 || std::abs(a.e - b.e) > 1e-4)
                ++wrong_place;
            if (std::abs(a.z - b.z) > 1e-3)
                ++wrong_z;
            most_missing = std::max(most_missing, a.still_retracted);
            most_extra   = std::max(most_extra, -a.still_retracted);
        }
        CHECK(wrong_tool == 0);
        CHECK(wrong_place == 0);
        CHECK(wrong_z == 0);
        // Rounding only: the E words have five decimals.
        CHECK(most_missing < 0.01);
        CHECK(most_extra < 0.01);
    }
}

} // namespace

TEST_CASE("Skipping a part never drops a tool change on a Bambu plate without a prime tower", "[ToolChangeSkip]")
{
    const std::vector<std::vector<int>> plates = { { 1, 2, 1 }, { 1, 2, 2 }, { 1, 1, 2 } };
    for (const std::vector<int> &filaments : plates) {
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", one nozzle")
        {
            const Options o;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", a nozzle per filament")
        {
            Options o;
            o.shared_nozzle = false;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", retraction at the layer change")
        {
            Options o;
            o.layer_retract = true;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", retraction at the layer change, a nozzle per filament")
        {
            Options o;
            o.layer_retract = true;
            o.shared_nozzle = false;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", no z-hop, no wipe")
        {
            Options o;
            o.z_hop = 0.;
            o.wipe  = false;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", absolute E")
        {
            Options o;
            o.relative_e = false;
            check_skipping(slice_parts(filaments, o), filaments, o);
        }
    }
}
