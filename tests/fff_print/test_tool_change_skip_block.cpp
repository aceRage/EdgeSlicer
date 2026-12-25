// A Bambu printer skips an object by dropping every line of its label blocks (M624 ... M625). On a plate printed by
// layer with several filaments and no prime tower the tool change follows the last object of the outgoing filament: it
// must not sit in that object's block, or skipping the object prints the rest with the wrong filament. Printed by object, a
// part of several filaments keeps its own tool changes in its blocks, but not its last one: the next part starts from it.
//
// The tests slice three parts, then run the G-code as a printer would, once complete and once per part with that
// part's blocks dropped. Every extrusion that is left must be the one of the complete print: same tool, same start and
// end, same Z, with the filament primed exactly (nothing still retracted, nothing primed twice).
// By object also: a part skipped half way or near its end, and a printer that ignores the change to the loaded filament.
// On the printers with two nozzles (H2D, H2C) or a hotend rack (H3C, P3C): the nozzle that prints must have the target temperature of the complete print too.
// On all Bambu printers: the fans must run as in the complete print.
// The skipping is simulated, it was not tried on a printer.

#include <catch2/catch.hpp>

#include "libslic3r/GCode/ObjectBlockFans.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"
#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <map>
#include <memory>
#include <set>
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
    double      second_retraction = 0.8; // the second filament's
    bool        tower         = false;
    bool        by_object     = false;
    bool        bambu         = true;
    bool        pressure_advance = false; // on: 0.02 for filament 1, 0.03 for filament 2, 0.04 for filament 3
};

const char *const PART_NAMES[] = { "part_1", "part_2", "part_3" };

// 10 x 10 mm, on 1-based filaments: one, or the walls and the infill (top and bottom too) on two.
struct Part
{
    Part(int filament) : walls(filament), infill(filament) {}
    Part(int walls, int infill, double height) : walls(walls), infill(infill), height(height) {}
    int    walls;
    int    infill;
    double height = 1.;
    // Object filament overrides (obj_* keys).
    DynamicPrintConfig overrides;
    Part &with(std::initializer_list<DynamicPrintConfig::SetDeserializeItem> items)
    {
        overrides.set_deserialize_strict(items);
        return *this;
    }
};

// Parts in a row. The change G-code ends as Bambu's do: the head left 3 mm above the print, somewhere else, the T command
// inside M620 / M621.
std::string slice_parts(const std::vector<Part> &parts, const Options &o)
{
    size_t n = 2;
    for (const Part &part : parts)
        n = std::max({ n, size_t(part.walls), size_t(part.infill) });
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders((unsigned int) n);
    config.set_num_filaments((unsigned int) n);
    std::vector<std::string> colours = { "#FF0000", "#00FF00", "#0000FF" };
    colours.resize(n);
    config.option<ConfigOptionFloats>("filament_diameter")->values          = std::vector<double>(n, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values            = std::vector<double>(n, 0.4);
    config.option<ConfigOptionStrings>("filament_colour")->values           = colours;
    config.option<ConfigOptionFloats>("retraction_length")->values          = std::vector<double>(n, 0.8);
    config.option<ConfigOptionFloats>("retraction_length")->values[1]       = o.second_retraction;
    config.option<ConfigOptionFloats>("retract_length_toolchange")->values  = std::vector<double>(n, 2.);
    config.option<ConfigOptionFloats>("retract_restart_extra")->values      = std::vector<double>(n, 0.);
    config.option<ConfigOptionFloats>("retract_restart_extra_toolchange")->values = std::vector<double>(n, 0.);
    config.option<ConfigOptionFloats>("z_hop")->values                      = std::vector<double>(n, o.z_hop);
    config.option<ConfigOptionBools>("wipe")->values                        = std::vector<unsigned char>(n, o.wipe);
    config.option<ConfigOptionBools>("retract_when_changing_layer")->values = std::vector<unsigned char>(n, o.layer_retract);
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
    if (o.pressure_advance) {
        config.option<ConfigOptionBools>("enable_pressure_advance")->values = std::vector<unsigned char>(n, 1);
        std::vector<double> pa;
        for (size_t i = 0; i < n; ++i)
            pa.push_back(0.02 + 0.01 * double(i));
        config.option<ConfigOptionFloats>("pressure_advance")->values = pa;
    }
    if (o.tower) {
        config.option<ConfigOptionFloats>("wipe_tower_x")->values    = { 150. };
        config.option<ConfigOptionFloats>("wipe_tower_y")->values    = { 150. };
        config.option<ConfigOptionFloat>("prime_tower_width")->value = 20.;
    }

    Print print;
    Model model;
    for (size_t i = 0; i < parts.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = PART_NAMES[i];
        object->add_volume(make_cube(10., 10., parts[i].height));
        object->add_instance()->set_offset(Vec3d(30. + 40. * double(i), 60., 0.));
        object->volumes.front()->config.set("extruder", parts[i].walls);
        if (parts[i].infill != parts[i].walls)
            for (const char *key : { "sparse_infill_filament", "solid_infill_filament", "top_surface_filament", "bottom_surface_filament" })
                object->config.set(key, parts[i].infill);
        object->config.apply(parts[i].overrides);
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
    int         block_no; // of that part's blocks, from 1; 0 outside
    std::string part;  // the part being printed ("; printing object"), or ""
};

std::vector<Line> read_lines(const std::string &gcode)
{
    std::vector<Line>  out;
    std::istringstream in(gcode);
    std::string        line, block, part, last_part;
    std::map<std::string, int> blocks;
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
            ++blocks[block = last_part];
        out.push_back({ code, block, block.empty() ? 0 : blocks[block], part });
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

// Runs the lines, those of `skipped`'s blocks dropped (from its block `from_block` on), and lists the extrusions. The
// retraction is followed per filament, or for the one nozzle every filament shares. ignore_loaded: M620 S<n>A ... M621 S<n>A
// does nothing when filament n is the loaded one, as Bambu's firmware is said to do. record / apply: the retraction of the
// incoming nozzle after each T line, by line.
std::vector<Extrusion> run(const std::vector<Line> &lines, const std::string &skipped, const Options &o, int from_block = 1, bool ignore_loaded = false,
                           std::map<size_t, double> *record = nullptr, const std::map<size_t, double> *apply = nullptr)
{
    bool                   ignoring = false;
    std::vector<Extrusion> out;
    std::map<int, double>  retracted;
    double                 x = 0., y = 0., z = 0., e = 0.;
    int                    tool = 0;
    for (const Line &l : lines) {
        if (!skipped.empty() && l.block == skipped && l.block_no >= from_block)
            continue;
        if (ignore_loaded && l.text.rfind("M620 S", 0) == 0)
            ignoring = std::atoi(l.text.c_str() + 6) == tool;
        if (ignoring) {
            ignoring = l.text.rfind("M621", 0) != 0;
            continue;
        }
        if (l.text[0] == 'T' && is_tool_change_line(l.text)) {
            tool = std::atoi(l.text.c_str() + 1);
            const size_t line_no = size_t(&l - lines.data());
            if (record)
                (*record)[line_no] = retracted[tool];
            if (apply)
                retracted[tool] = apply->at(line_no);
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

// The extrusions left of a print with a part skipped, against those of the complete print. `filaments`: the parts', if each
// has one.
void check_extrusions(const std::vector<Extrusion> &left, const std::vector<Extrusion> &expected, const std::vector<int> &filaments)
{
    REQUIRE(left.size() == expected.size());

    size_t wrong_tool = 0, wrong_place = 0, wrong_z = 0;
    double most_missing = 0., most_extra = 0.;
    for (size_t i = 0; i < left.size(); ++i) {
        const Extrusion &a = left[i], &b = expected[i];
        const auto       part = std::find(std::begin(PART_NAMES), std::end(PART_NAMES), a.part);
        if (part == std::end(PART_NAMES) || a.tool != b.tool ||
            (!filaments.empty() && a.tool != filaments[size_t(part - std::begin(PART_NAMES))] - 1))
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

std::vector<Extrusion> without_part(const std::vector<Extrusion> &extrusions, const std::string &part)
{
    std::vector<Extrusion> out;
    std::copy_if(extrusions.begin(), extrusions.end(), std::back_inserter(out), [&](const Extrusion &x) { return x.part != part || part.empty(); });
    return out;
}

// By layer: the complete print and the print without each part in turn.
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
        check_extrusions(run(lines, skipped, o), without_part(full, skipped), filaments);
    }
}

// By object: also with a part skipped after some of its blocks, for a printer that runs or ignores a change to the loaded
// filament.
void check_skipping_by_object(const std::string &gcode, const std::vector<Part> &parts, const Options &o)
{
    const std::vector<Line>      lines = read_lines(gcode);
    const std::vector<Extrusion> full  = run(lines, "", o);
    std::vector<int>             filaments;
    std::map<std::string, int>   blocks;
    for (const Line &l : lines)
        if (!l.block.empty())
            blocks[l.block] = l.block_no;
    REQUIRE(blocks.size() == parts.size());
    REQUIRE(std::any_of(lines.begin(), lines.end(), [](const Line &l) { return l.text.rfind("M620", 0) == 0; }));

    // The complete print: each part with its filaments, one part after the other.
    for (size_t i = 0; i < parts.size(); ++i) {
        std::set<int> tools;
        for (const Extrusion &x : full)
            if (x.part == PART_NAMES[i])
                tools.insert(x.tool + 1);
        CHECK(tools == std::set<int>{ parts[i].walls, parts[i].infill });
        if (parts[i].walls == parts[i].infill)
            filaments.push_back(parts[i].walls);
    }
    if (filaments.size() < parts.size())
        filaments.clear();
    // With a nozzle per filament a skipped part's own changes leave the nozzles retracted otherwise than the slicer thinks.
    // The change G-code of the printers with two nozzles (H2D) corrects that: it names the retraction the incoming nozzle is
    // to have (M983.3 R). The G-code here does not, so take it from the complete print.
    std::map<size_t, double> after_change;
    const bool               change_sets_retraction = !o.shared_nozzle && filaments.empty();
    if (change_sets_retraction)
        run(lines, "", o, 1, false, &after_change);
    check_extrusions(full, full, filaments);

    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string skipped = PART_NAMES[i];
        const int         last    = blocks[skipped];
        for (int from_block : std::set<int>{ 1, std::min(2, last), (last + 1) / 2, std::max(1, last - 1), last })
            for (bool ignore_loaded : { false, true }) {
                INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last << (ignore_loaded ? ", loaded filament ignored" : ""));
                check_extrusions(without_part(run(lines, skipped, o, from_block, ignore_loaded, nullptr, change_sets_retraction ? &after_change : nullptr), skipped),
                                 without_part(full, skipped), filaments);
            }
    }
}

// Parts with their own retraction or z-hop (object filament overrides), with or without a tool change on the plate: each part
// skipped from several of its blocks. What is left, the prime tower too, must have the tool, the place, the Z and the
// retraction of the complete print, in which every part is primed exactly (not checked for a prime tower with a nozzle per
// filament: there the change G-code of the real printers sets the retraction of the incoming nozzle, the one here does not).
void check_skipping_overrides(const std::string &gcode, size_t parts, const Options &o)
{
    const std::vector<Line>      lines = read_lines(gcode);
    const std::vector<Extrusion> full  = run(lines, "", o);
    std::map<std::string, int>   blocks;
    for (const Line &l : lines)
        if (!l.block.empty())
            blocks[l.block] = l.block_no;
    REQUIRE(blocks.size() == parts);
    REQUIRE(!full.empty());
    if (o.shared_nozzle || !o.tower)
        CHECK(std::none_of(full.begin(), full.end(), [](const Extrusion &x) { return !x.part.empty() && std::abs(x.still_retracted) > 0.01; }));

    std::map<size_t, double> after_change;
    const bool               change_sets_retraction = !o.shared_nozzle;
    if (change_sets_retraction)
        run(lines, "", o, 1, false, &after_change);
    for (size_t i = 0; i < parts; ++i) {
        const std::string            skipped  = PART_NAMES[i];
        const int                    last     = blocks[skipped];
        const std::vector<Extrusion> expected = without_part(full, skipped);
        for (int from_block : std::set<int>{ 1, std::min(2, last), (last + 1) / 2, std::max(1, last - 1), last }) {
            INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last);
            const std::vector<Extrusion> left = without_part(
                run(lines, skipped, o, from_block, false, nullptr, change_sets_retraction ? &after_change : nullptr), skipped);
            REQUIRE(left.size() == expected.size());
            size_t wrong_tool = 0, wrong_place = 0, wrong_z = 0, wrong_retraction = 0;
            for (size_t k = 0; k < left.size(); ++k) {
                const Extrusion &a = left[k], &b = expected[k];
                wrong_tool += a.tool != b.tool ? 1 : 0;
                wrong_place += std::hypot(a.x0 - b.x0, a.y0 - b.y0) > 1e-3 || std::hypot(a.x1 - b.x1, a.y1 - b.y1) > 1e-3 ? 1 : 0;
                wrong_z += std::abs(a.z - b.z) > 1e-3 ? 1 : 0;
                wrong_retraction += std::abs(a.still_retracted - b.still_retracted) > 0.01 ? 1 : 0;
            }
            CHECK(wrong_tool == 0);
            CHECK(wrong_place == 0);
            CHECK(wrong_z == 0);
            CHECK(wrong_retraction == 0);
        }
    }
}

// The pressure advance at every extrusion, each part skipped from several of its blocks, for a printer that runs or ignores a
// change to the loaded filament: the part's own value (obj_pressure_advance), else that of the filament loaded. The prime
// tower never prints with a part's.
void check_pressure_advance(const std::string &gcode, const std::vector<Part> &parts)
{
    const std::vector<Line>    lines = read_lines(gcode);
    std::map<std::string, int> blocks;
    for (const Line &l : lines)
        if (!l.block.empty())
            blocks[l.block] = l.block_no;
    REQUIRE(blocks.size() == parts.size());
    std::map<std::string, double> own;
    for (size_t i = 0; i < parts.size(); ++i)
        if (const auto *opt = parts[i].overrides.option<ConfigOptionFloat>("obj_pressure_advance"); opt != nullptr)
            own[PART_NAMES[i]] = opt->value;

    for (size_t s = 0; s <= parts.size(); ++s) {
        const std::string skipped = s == 0 ? std::string() : PART_NAMES[s - 1];
        const int         last    = s == 0 ? 1 : blocks[skipped];
        for (int from_block : std::set<int>{ 1, std::min(2, last), (last + 1) / 2, std::max(1, last - 1), last })
            for (bool ignore_loaded : { false, true }) {
                INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last << (ignore_loaded ? ", loaded filament ignored" : ""));
                double pa = -1.;
                int    tool = 0;
                bool   ignoring = false;
                size_t extrusions = 0, wrong = 0;
                for (const Line &l : lines) {
                    if (!skipped.empty() && l.block == skipped && l.block_no >= from_block)
                        continue;
                    if (ignore_loaded && l.text.rfind("M620 S", 0) == 0)
                        ignoring = std::atoi(l.text.c_str() + 6) == tool;
                    if (ignoring) {
                        ignoring = l.text.rfind("M621", 0) != 0;
                        continue;
                    }
                    if (l.text[0] == 'T' && is_tool_change_line(l.text))
                        tool = std::atoi(l.text.c_str() + 1);
                    else if (l.text.rfind("M900 K", 0) == 0)
                        pa = std::atof(l.text.c_str() + 6);
                    else if (l.text.rfind("G1 ", 0) == 0 && l.text.find(" E") != std::string::npos && l.text.find(" E-") == std::string::npos &&
                             (l.text.find('X') != std::string::npos || l.text.find('Y') != std::string::npos) && (l.part.empty() || l.part != skipped)) {
                        ++extrusions;
                        const auto it = own.find(l.part);
                        if (l.part.empty())
                            wrong += std::any_of(own.begin(), own.end(), [pa](const auto &x) { return std::abs(x.second - pa) < 1e-6; }) ? 1 : 0;
                        else
                            wrong += std::abs(pa - (it != own.end() ? it->second : 0.02 + 0.01 * tool)) > 1e-6 ? 1 : 0;
                    }
                }
                CHECK(extrusions > 0);
                CHECK(wrong == 0);
            }
    }
}

// The number of filament changes inside the parts' blocks.
size_t changes_in_blocks(const std::string &gcode)
{
    const std::vector<Line> lines = read_lines(gcode);
    return size_t(std::count_if(lines.begin(), lines.end(), [](const Line &l) { return l.text.rfind("M620 S", 0) == 0 && !l.block.empty(); }));
}

// The temperatures, on the real profiles of the printers with two nozzles. While one nozzle prints, the slicer lets the other
// one cool down and heats it back in time for its next use (GCode/PreCoolingInjector). Those M104 lines are placed by time.
PresetBundle &skip_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("tcskip_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    auto loaded = std::make_unique<PresetBundle>();
    loaded->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    bundle = std::move(loaded);
    return *bundle;
}

struct NozzlePlate
{
    const char      *printer; // "H2D" or "H2C"; for the fans also "X1C", "P2S", "H3C"
    std::vector<int> nozzle;  // of each filament: 1 left, 2 right (filament_map); one nozzle: 1
    bool             by_object  = false;
    bool             tower      = false;
    bool             second_abs = false; // filament 2 is ABS, with other fan speeds than the PLA
    int              other_layers  = -1;    // nozzle_temperature of every filament, -1: the preset's
    bool             object_towers = false; // by object: a prime tower for each part
};

struct NozzlePart
{
    int    walls;
    int    infill;
    double height;
    double size  = 12.;
    int    top   = 0; // the filament of the top surface, 0: the infill's
    DynamicPrintConfig overrides = {}; // object filament overrides (obj_* keys)
};

std::string slice_nozzle_parts(const std::vector<NozzlePart> &parts, const NozzlePlate &plate)
{
    PresetBundle     &b        = skip_bundle();
    const std::string name     = plate.printer;
    const std::string filament = "Bambu PLA Basic @BBL " + name;
    const bool        two_nozzles = name == "H2D" || name == "H2C";
    const bool        small_bed   = name == "X1C" || name == "P2S" || name == "P3C"; // 256 mm
    REQUIRE(b.printers.select_preset_by_name("Bambu Lab " + (name == "X1C" ? "X1 Carbon" : name) + " 0.4 nozzle", true));
    REQUIRE(b.prints.select_preset_by_name("0.20mm Standard @BBL " + name, true));
    REQUIRE(b.filaments.select_preset_by_name(filament, true));
    std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043" };
    colours.resize(plate.nozzle.size());
    b.filament_presets = { filament };
    b.set_num_filaments(unsigned(colours.size()), colours);
    b.filament_presets     = std::vector<std::string>(colours.size(), filament);
    if (plate.second_abs) {
        REQUIRE(b.filaments.find_preset("Bambu ABS @BBL " + name) != nullptr);
        b.filament_presets[1] = "Bambu ABS @BBL " + name;
    }
    DynamicPrintConfig cfg = b.full_config_secure();
    std::string        map;
    for (int nozzle : plate.nozzle)
        map += (map.empty() ? "" : ",") + std::to_string(nozzle);
    cfg.set_deserialize_strict({
        { "enable_prime_tower", plate.tower ? "1" : "0" },
        { "wipe_tower_x", 40. },
        { "wipe_tower_y", small_bed ? 180. : 250. },
        { "print_sequence", plate.by_object ? "by object" : "by layer" },
    });
    if (two_nozzles)
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", map } });
    if (plate.other_layers >= 0)
        for (int &temperature : cfg.option<ConfigOptionInts>("nozzle_temperature")->values)
            temperature = plate.other_layers;
    if (plate.object_towers)
        cfg.set_deserialize_strict({ { "enable_prime_tower", "1" }, { "prime_tower_per_object", "1" } });

    Print print;
    Model model;
    for (size_t i = 0; i < parts.size(); ++i) {
        const NozzlePart &part   = parts[i];
        ModelObject      *object = model.add_object();
        object->name             = PART_NAMES[i];
        object->add_volume(make_cube(part.size, part.size, part.height));
        object->add_instance()->set_offset(small_bed ? Vec3d(35. + 85. * double(i), 100., 0.) : Vec3d(60. + 105. * double(i), 150., 0.));
        object->volumes.front()->config.set("extruder", part.walls);
        for (const char *key : { "sparse_infill_filament", "solid_infill_filament", "top_surface_filament", "bottom_surface_filament" })
            object->config.set(key, part.infill);
        if (part.top > 0)
            object->config.set("top_surface_filament", part.top);
        object->config.apply(part.overrides);
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = true;
    print.apply(model, cfg);
    print.is_BBL_printer() = true;
    print.validate();
    print.set_status_silent();
    return Slic3r::Test::gcode(print);
}

struct NozzleState
{
    std::string part;
    int         tool;
    int         printing; // the target of the nozzle that prints
    int         idle;     // of the other one
};

// M104 T names the nozzle: 1 is the left one, 0 the right one.
int nozzle_of(int filament, const NozzlePlate &plate)
{
    return filament >= 0 && size_t(filament) < plate.nozzle.size() && plate.nozzle[size_t(filament)] == 1 ? 1 : 0;
}

// The targets at every extrusion, the lines of `skipped`'s blocks dropped as in run(). Only the M104 / M109 lines count, not
// what the firmware may set by itself at a tool change. unchanged: counts the slicer's timed lines ("N0") that set the target
// the nozzle already has.
std::vector<NozzleState> run_nozzles(const std::vector<Line> &lines, const std::string &skipped, const NozzlePlate &plate, int from_block = 1,
                                     bool ignore_loaded = false, size_t *unchanged = nullptr)
{
    std::vector<NozzleState> out;
    int                      target[2] = { 0, 0 };
    int                      tool      = -1;
    bool                     ignoring  = false;
    for (const Line &l : lines) {
        if (!skipped.empty() && l.block == skipped && l.block_no >= from_block)
            continue;
        if (ignore_loaded && l.text.rfind("M620 S", 0) == 0)
            ignoring = std::atoi(l.text.c_str() + 6) == tool;
        if (ignoring) {
            ignoring = l.text.rfind("M621", 0) != 0;
            continue;
        }
        if (l.text[0] == 'T' && is_tool_change_line(l.text)) {
            if (const int t = std::atoi(l.text.c_str() + 1); t < int(plate.nozzle.size()))
                tool = t;
            continue;
        }
        std::istringstream words(l.text);
        std::string        command, w;
        words >> command;
        if (command == "M104" || command == "M109") {
            int  nozzle = nozzle_of(tool, plate), temperature = -1;
            bool timed = false;
            while (words >> w) {
                if (w[0] == 'T')
                    nozzle = std::atoi(w.c_str() + 1);
                else if (w[0] == 'S')
                    temperature = std::atoi(w.c_str() + 1);
                else if (w == "N0")
                    timed = true;
            }
            if (temperature >= 0 && (nozzle == 0 || nozzle == 1)) {
                if (unchanged != nullptr && timed && target[nozzle] == temperature)
                    ++*unchanged;
                target[nozzle] = temperature;
            }
        } else if (command == "G1" || command == "G2" || command == "G3") {
            bool   xy = false;
            double e  = 0.;
            while (words >> w) {
                xy |= w[0] == 'X' || w[0] == 'Y';
                if (w[0] == 'E')
                    e = std::atof(w.c_str() + 1);
            }
            if (xy && e > 0. && !l.part.empty())
                out.push_back({ l.part, tool, target[nozzle_of(tool, plate)], target[1 - nozzle_of(tool, plate)] });
        }
    }
    return out;
}

// Whichever part is skipped, from whichever of its blocks: the extrusions left have the tool and the nozzle that
// prints has the target of the complete print. By layer the idle nozzle too. Not by object: the skipped part's own tool changes
// are dropped with the pre-cools that follow them, so the idle nozzle can stay warm. Returns the number of temperature lines
// inside the blocks.
size_t check_nozzle_temperatures(const std::string &gcode, size_t parts, const NozzlePlate &plate)
{
    const std::vector<Line>        lines = read_lines(gcode);
    const std::vector<NozzleState> full  = run_nozzles(lines, "", plate);
    std::map<std::string, int>     blocks;
    size_t                         in_block = 0;
    for (const Line &l : lines)
        if (!l.block.empty()) {
            blocks[l.block] = l.block_no;
            in_block += l.text.rfind("M104", 0) == 0 ? 1 : 0;
        }
    REQUIRE(blocks.size() == parts);
    REQUIRE(!full.empty());

    for (size_t i = 0; i < parts; ++i) {
        const std::string        skipped = PART_NAMES[i];
        const int                last    = blocks[skipped];
        std::vector<NozzleState> expected;
        std::copy_if(full.begin(), full.end(), std::back_inserter(expected), [&](const NozzleState &x) { return x.part != skipped; });
        for (int from_block : std::set<int>{ 1, std::min(2, last), (last + 1) / 2, std::max(1, last - 1), last })
            for (bool ignore_loaded : { false, true }) {
                INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last << (ignore_loaded ? ", loaded filament ignored" : ""));
                std::vector<NozzleState> left = run_nozzles(lines, skipped, plate, from_block, ignore_loaded);
                left.erase(std::remove_if(left.begin(), left.end(), [&](const NozzleState &x) { return x.part == skipped; }), left.end());
                REQUIRE(left.size() == expected.size());
                size_t wrong_tool = 0, wrong_printing = 0, wrong_idle = 0;
                for (size_t x = 0; x < left.size(); ++x) {
                    wrong_tool += left[x].tool != expected[x].tool ? 1 : 0;
                    wrong_printing += left[x].printing != expected[x].printing ? 1 : 0;
                    wrong_idle += left[x].idle != expected[x].idle ? 1 : 0;
                }
                CHECK(wrong_tool == 0);
                CHECK(wrong_printing == 0);
                if (!plate.by_object)
                    CHECK(wrong_idle == 0);
            }
    }
    return in_block;
}

// Parts with their own nozzle temperature (obj_nozzle_temperature_delta), `plain`: the same plate without. Every part prints
// `deltas` degrees from its filament's temperature. Before a nozzle's first use the G-code may name no print temperature for
// it, with or without overrides (M620.10 P names it to the firmware): then that is accepted too, and so is the temperature
// M620.10 names at a change between two filaments of one nozzle, where the G-code has no M104 either. Neither on a plate printed
// by object with different changes on one filament (OBJ_NOZZLE_TEMPERATURE): there every change is followed by an M104. pre_heats: the slicer's timed pre-heats are to the temperature the nozzle
// then prints at. Not by layer: there a part's own temperature starts and ends with its visit.
void check_own_temperatures(const std::string &gcode, const std::string &plain, const std::vector<int> &deltas, const NozzlePlate &plate, bool pre_heats)
{
    const std::vector<Line>        lines = read_lines(gcode);
    const std::vector<NozzleState> own   = run_nozzles(lines, "", plate), base = run_nozzles(read_lines(plain), "", plate);
    REQUIRE(own.size() == base.size());
    // What the last change named for the nozzle, by extrusion; -1 after an M104 / M109 for it.
    std::vector<int> named;
    {
        int tool = -1, next = -1, at[2] = { -1, -1 };
        for (const Line &l : lines) {
            const std::string &t = l.text;
            if (t.rfind("M620.10 A1", 0) == 0) {
                if (const size_t p = t.find(" P"); p != std::string::npos)
                    next = std::atoi(t.c_str() + p + 2);
            } else if (t[0] == 'T' && is_tool_change_line(t)) {
                if (const int n = std::atoi(t.c_str() + 1); n < int(plate.nozzle.size())) {
                    tool                      = n;
                    at[nozzle_of(tool, plate)] = next;
                }
            } else if (t.rfind("M104", 0) == 0 || t.rfind("M109", 0) == 0) {
                const size_t p      = t.find(" T");
                const int    nozzle = p != std::string::npos ? std::atoi(t.c_str() + p + 2) : nozzle_of(tool, plate);
                if (nozzle == 0 || nozzle == 1)
                    at[nozzle] = -1;
            } else if (t[0] == 'G' && !l.part.empty() && t.find(" E") != std::string::npos && t.find(" E-") == std::string::npos &&
                       (t.find('X') != std::string::npos || t.find('Y') != std::string::npos))
                named.push_back(at[nozzle_of(tool, plate)]);
        }
    }
    REQUIRE(named.size() == own.size());
    const bool strict = gcode.find("; OBJ_NOZZLE_TEMPERATURE") != std::string::npos;
    size_t      wrong = 0;
    std::string first_wrong;
    const int   filament_temperature = std::max_element(base.begin(), base.end(), [](const auto &a, const auto &b) { return a.printing < b.printing; })->printing;
    for (size_t i = 0; i < own.size(); ++i) {
        const size_t part = size_t(std::find(std::begin(PART_NAMES), std::end(PART_NAMES), own[i].part) - std::begin(PART_NAMES));
        REQUIRE(part < deltas.size());
        const bool unset = base[i].printing != filament_temperature && own[i].printing == base[i].printing;
        if (own[i].tool != base[i].tool || (own[i].printing != filament_temperature + deltas[part] && (strict || (named[i] != filament_temperature + deltas[part] && !unset))))
            if (++wrong == 1)
                first_wrong = "extrusion " + std::to_string(i) + ", " + own[i].part + ", tool " + std::to_string(own[i].tool) + ": " +
                              std::to_string(own[i].printing) + ", without overrides " + std::to_string(base[i].printing);
    }
    INFO(first_wrong);
    CHECK(wrong == 0);
    if (!pre_heats)
        return;
    size_t extrusion = 0, wrong_pre_heat = 0;
    int    tool = -1, pending[2] = { -1, -1 };
    for (const Line &l : lines) {
        if (l.text[0] == 'T' && is_tool_change_line(l.text)) {
            if (const int t = std::atoi(l.text.c_str() + 1); t < int(plate.nozzle.size()))
                tool = t;
        } else if (l.text.rfind("M104 T", 0) == 0 && l.text.find(" N0 W") != std::string::npos) {
            if (const int nozzle = std::atoi(l.text.c_str() + 6); nozzle == 0 || nozzle == 1)
                pending[nozzle] = std::atoi(l.text.c_str() + l.text.find('S') + 1);
        } else if (!l.part.empty() && l.text.find(" E") != std::string::npos && l.text.find(" E-") == std::string::npos &&
                   (l.text.find('X') != std::string::npos || l.text.find('Y') != std::string::npos) && l.text[0] == 'G') {
            REQUIRE(extrusion < own.size());
            int &heated = pending[nozzle_of(tool, plate)];
            wrong_pre_heat += heated >= 0 && heated != own[extrusion].printing ? 1 : 0;
            heated = -1;
            ++extrusion;
        }
    }
    CHECK(wrong_pre_heat == 0);
}

// The fans, by number, at every extrusion, the lines of `skipped`'s blocks dropped as in run(). 1 is the part fan: Bambu
// printers read M106 without P, and M107, as P1. The lines between M622 and M623 run only when a printer flag says so: left out.
struct FanState
{
    std::string                part;
    std::map<std::string, int> fans;
};

std::vector<FanState> run_fans(const std::vector<Line> &lines, const std::string &skipped, int from_block = 1, bool ignore_loaded = false)
{
    std::vector<FanState>      out;
    std::map<std::string, int> fans;
    int                        tool = -1, conditional = 0;
    bool                       ignoring = false;
    for (const Line &l : lines) {
        if (!skipped.empty() && l.block == skipped && l.block_no >= from_block)
            continue;
        if (ignore_loaded && l.text.rfind("M620 S", 0) == 0)
            ignoring = std::atoi(l.text.c_str() + 6) == tool;
        if (ignoring) {
            ignoring = l.text.rfind("M621", 0) != 0;
            continue;
        }
        std::istringstream words(l.text);
        std::string        command, w;
        words >> command;
        if (command[0] == 'T' && is_tool_change_line(l.text)) {
            if (const int t = std::atoi(command.c_str() + 1); t < 255)
                tool = t;
        } else if (command == "M622")
            ++conditional;
        else if (command == "M623")
            --conditional;
        else if ((command == "M106" || command == "M107") && conditional == 0) {
            std::string fan   = "1";
            int         speed = command == "M107" ? 0 : 255;
            while (words >> w)
                if (w[0] == 'P')
                    fan = w.substr(1);
                else if (w[0] == 'S')
                    speed = std::atoi(w.c_str() + 1);
            fans[fan] = speed;
        } else if (command == "G1" || command == "G2" || command == "G3") {
            bool   xy = false;
            double e  = 0.;
            while (words >> w) {
                xy |= w[0] == 'X' || w[0] == 'Y';
                if (w[0] == 'E')
                    e = std::atof(w.c_str() + 1);
            }
            if (xy && e > 0. && !l.part.empty())
                out.push_back({ l.part, fans });
        }
    }
    return out;
}

// Whichever part is skipped, from whichever of its blocks, and whether or not the printer runs a change to the loaded filament:
// the extrusions left have the fans of the complete print.
void check_fans(const std::string &gcode, size_t parts)
{
    const std::vector<Line>     lines = read_lines(gcode);
    const std::vector<FanState> full  = run_fans(lines, "");
    std::map<std::string, int>  blocks;
    for (const Line &l : lines)
        if (!l.block.empty())
            blocks[l.block] = l.block_no;
    REQUIRE(blocks.size() == parts);
    REQUIRE(!full.empty());
    // The part fan runs at more than one speed: there is something to lose.
    std::set<int> speeds;
    for (const FanState &x : full)
        if (auto it = x.fans.find("1"); it != x.fans.end())
            speeds.insert(it->second);
    REQUIRE(speeds.size() > 1);

    for (size_t i = 0; i < parts; ++i) {
        const std::string     skipped = PART_NAMES[i];
        const int             last    = blocks[skipped];
        std::vector<FanState> expected;
        std::copy_if(full.begin(), full.end(), std::back_inserter(expected), [&](const FanState &x) { return x.part != skipped; });
        for (int from_block = 1; from_block <= last; ++from_block)
            for (bool ignore_loaded : { false, true }) {
                INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last << (ignore_loaded ? ", loaded filament ignored" : ""));
                std::vector<FanState> left = run_fans(lines, skipped, from_block, ignore_loaded);
                left.erase(std::remove_if(left.begin(), left.end(), [&](const FanState &x) { return x.part == skipped; }), left.end());
                REQUIRE(left.size() == expected.size());
                size_t wrong = 0;
                for (size_t x = 0; x < left.size(); ++x)
                    wrong += left[x].fans != expected[x].fans ? 1 : 0;
                CHECK(wrong == 0);
            }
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
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", a nozzle per filament")
        {
            Options o;
            o.shared_nozzle = false;
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", retraction at the layer change")
        {
            Options o;
            o.layer_retract = true;
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", retraction at the layer change, a nozzle per filament")
        {
            Options o;
            o.layer_retract = true;
            o.shared_nozzle = false;
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", no z-hop, no wipe")
        {
            Options o;
            o.z_hop = 0.;
            o.wipe  = false;
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
        DYNAMIC_SECTION("filaments " << filaments[0] << filaments[1] << filaments[2] << ", absolute E")
        {
            Options o;
            o.relative_e = false;
            check_skipping(slice_parts(std::vector<Part>(filaments.begin(), filaments.end()), o), filaments, o);
        }
    }
}

TEST_CASE("Skipping a part of a Bambu plate printed by object leaves the next part its filament", "[ToolChangeSkip]")
{
    // 0.2 mm layers: a part of two filaments ends on the one it starts with after an even number of layers, on the other
    // after an odd one.
    const std::vector<std::pair<const char *, std::vector<Part>>> plates = {
        { "two filaments, then one filament each", { { 1, 2, 1. }, { 2, 2, 1. }, { 1, 1, 1. } } },
        { "two filaments in every part", { { 1, 2, 1. }, { 2, 1, 1. }, { 1, 2, 1. } } },
        { "two filaments in every part, even layers", { { 1, 2, 0.8 }, { 1, 2, 0.8 }, { 1, 2, 1. } } },
        { "one filament, then two, then one", { { 1, 1, 1. }, { 1, 2, 1. }, { 2, 2, 1. } } },
        { "three filaments", { { 1, 2, 1. }, { 2, 3, 1. }, { 3, 3, 1. } } },
        { "one filament each, 1-2-1", { 1, 2, 1 } },
        { "one filament each, 1-2-2", { 1, 2, 2 } },
        { "one filament each, 1-1-2", { 1, 1, 2 } },
    };
    for (const auto &[name, parts] : plates) {
        Options o;
        o.by_object = true;
        DYNAMIC_SECTION(name << ", one nozzle") { check_skipping_by_object(slice_parts(parts, o), parts, o); }
        DYNAMIC_SECTION(name << ", a nozzle per filament")
        {
            o.shared_nozzle = false;
            check_skipping_by_object(slice_parts(parts, o), parts, o);
        }
        DYNAMIC_SECTION(name << ", retraction at the layer change")
        {
            o.layer_retract = true;
            check_skipping_by_object(slice_parts(parts, o), parts, o);
        }
        DYNAMIC_SECTION(name << ", another retraction length for the second filament")
        {
            o.layer_retract     = true;
            o.second_retraction = 0.5;
            check_skipping_by_object(slice_parts(parts, o), parts, o);
        }
        DYNAMIC_SECTION(name << ", no z-hop, no wipe")
        {
            o.z_hop = 0.;
            o.wipe  = false;
            check_skipping_by_object(slice_parts(parts, o), parts, o);
        }
        DYNAMIC_SECTION(name << ", absolute E")
        {
            o.relative_e = false;
            check_skipping_by_object(slice_parts(parts, o), parts, o);
        }
    }
}

TEST_CASE("Skipping a part of a Bambu plate leaves the parts with their own retraction or z-hop as they were", "[ToolChangeSkip][ObjectFilamentOverrides]")
{
    // The travel to a part retracts and lifts by that part's own values, in the block of the part before it.
    struct Overrides { const char *name; std::vector<std::vector<std::pair<std::string, std::string>>> parts; };
    const std::vector<Overrides> overrides = {
        { "a longer retraction on the second", { {}, { { "obj_retraction_length", "3" } }, {} } },
        { "a shorter retraction on the first, none on the third", { { { "obj_retraction_length", "0.3" } }, {}, { { "obj_retraction_length", "0" } } } },
        { "no z-hop on the last two", { {}, { { "obj_z_hop", "0" } }, { { "obj_z_hop", "0" } } } },
        { "no retraction on short travels of the second", { {}, { { "obj_retraction_minimum_travel", "200" }, { "obj_z_hop", "0" } }, {} } },
    };
    const std::vector<std::pair<const char *, std::vector<Part>>> plates = {
        { "one filament", { 1, 1, 1 } },
        { "one filament each, 1-2-1", { 1, 2, 1 } },
        { "one filament each, 1-2-2", { 1, 2, 2 } },
        { "two filaments in two parts", { { 1, 2, 1. }, { 2, 1, 1. }, { 1, 1, 1. } } },
    };
    for (const Overrides &set : overrides)
        for (const auto &[name, plain] : plates) {
            std::vector<Part> parts = plain;
            for (size_t i = 0; i < parts.size(); ++i)
                for (const auto &[key, value] : set.parts[i])
                    parts[i].with({ { key, value } });
            for (int mode = 0; mode < 3; ++mode)
                for (bool shared : { true, false }) {
                    // One filament: no tower, one nozzle.
                    if (&plain == &plates.front().second && (mode == 1 || !shared))
                        continue;
                    DYNAMIC_SECTION(set.name << ", " << name << (mode == 0 ? ", by layer" : mode == 1 ? ", by layer with a prime tower" : ", by object")
                                             << (shared ? "" : ", a nozzle per filament"))
                    {
                        Options o;
                        o.shared_nozzle = shared;
                        o.layer_retract = true;
                        o.tower         = mode == 1;
                        o.by_object     = mode == 2;
                        check_skipping_overrides(slice_parts(parts, o), parts.size(), o);
                    }
                }
        }
}

TEST_CASE("Skipping a part of a Bambu plate leaves the others their pressure advance", "[ToolChangeSkip][ObjectFilamentOverrides]")
{
    const std::vector<std::pair<const char *, std::vector<Part>>> plates = {
        { "one filament each, 1-2-1", { 1, 2, 1 } },
        { "one filament each, 1-2-2", { 1, 2, 2 } },
        { "two filaments in every part", { { 1, 2, 1. }, { 2, 1, 1. }, { 1, 2, 1. } } },
        { "three filaments", { { 1, 2, 1. }, { 2, 3, 1. }, { 3, 3, 1. } } },
    };
    for (const auto &[name, plain] : plates)
        for (int mode = 0; mode < 3; ++mode)
            for (int set = 0; set < 3; ++set) {
                std::vector<Part> parts = plain;
                if (set != 1)
                    parts[0].with({ { "obj_pressure_advance", "0.05" } });
                if (set != 0)
                    parts[1].with({ { "obj_pressure_advance", "0.06" }, { "obj_retraction_length", "2.5" } });
                DYNAMIC_SECTION(name << (mode == 0 ? ", by layer" : mode == 1 ? ", by layer with a prime tower" : ", by object") << ", set on "
                                     << (set == 0 ? "the first" : set == 1 ? "the second" : "both"))
                {
                    Options o;
                    o.layer_retract    = true;
                    o.pressure_advance = true;
                    o.tower            = mode == 1;
                    o.by_object        = mode == 2;
                    const std::string gcode = slice_parts(parts, o);
                    check_pressure_advance(gcode, parts);
                    // With a prime tower the blocks are neutral only for parts with their own retraction or z-hop.
                    if (!o.tower || set != 0)
                        check_skipping_overrides(gcode, parts.size(), o);
                    // By object the part's own changes stay in its blocks, as without the overrides.
                    if (o.by_object)
                        CHECK(changes_in_blocks(gcode) == changes_in_blocks(slice_parts(plain, o)));
                }
            }
}

TEST_CASE("Print by object keeps a part's own tool changes in its label blocks", "[ToolChangeSkip]")
{
    // A skipped part must not make its many tool changes, only the last one.
    Options o;
    o.by_object            = true;
    const auto lines       = read_lines(slice_parts({ { 1, 2, 1. }, { 2, 2, 1. }, { 1, 1, 1. } }, o));
    size_t     inside      = 0, last = 0;
    bool       last_inside = false;
    for (size_t i = 0; i < lines.size() && lines[i].part != PART_NAMES[1]; ++i)
        if (lines[i].text.rfind("M620 S", 0) == 0) {
            last        = i;
            last_inside = !lines[i].block.empty();
            inside += last_inside ? 1 : 0;
        }
    REQUIRE(last > 0);
    CHECK(inside >= 2);
    CHECK(!last_inside);
}

TEST_CASE("Skipping a part of a plate printed by layer leaves both nozzles their temperatures", "[ToolChangeSkip][BambuPreCool]")
{
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 1.6, 20. }, { 2, 2, 1.6, 20. }, { 1, 1, 1.6, 20. } } },
        { "two filaments in some parts", { { 1, 2, 1.6, 20. }, { 2, 2, 1.6 }, { 1, 1, 1.6, 20. } } },
    };
    for (const char *printer : { "H2D", "H2C" })
        for (bool tower : { false, true })
            for (const auto &[name, parts] : plates)
                DYNAMIC_SECTION(printer << (tower ? ", prime tower, " : ", no tower, ") << name)
                {
                    const NozzlePlate plate{ printer, { 1, 2 }, false, tower };
                    // Not a plate the slicer happened to place no line in a block of.
                    CHECK(check_nozzle_temperatures(slice_nozzle_parts(parts, plate), parts.size(), plate) > 0);
                }
    DYNAMIC_SECTION("H2D, three filaments")
    {
        const NozzlePlate             plate{ "H2D", { 1, 2, 1 } };
        const std::vector<NozzlePart> parts = { { 1, 2, 1.6, 20. }, { 3, 1, 1.6, 20. }, { 2, 3, 1.6, 20. } };
        CHECK(check_nozzle_temperatures(slice_nozzle_parts(parts, plate), parts.size(), plate) > 0);
    }
}

TEST_CASE("Skipping a part of a plate printed by object leaves the printing nozzle its temperature", "[ToolChangeSkip][BambuPreCool]")
{
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 1. }, { 2, 2, 1. }, { 1, 1, 1. } } },
        { "two filaments, then one each", { { 1, 2, 1. }, { 2, 2, 1. }, { 1, 1, 1. } } },
        { "two filaments in every part", { { 1, 2, 1.2 }, { 2, 1, 1. }, { 1, 2, 1. } } },
        { "a third filament on the first one's nozzle", { { 1, 2, 1.2 }, { 1, 3, 1. }, { 2, 2, 1. } } },
        { "a third filament on top", { { 1, 2, 1.2, 12., 3 }, { 3, 3, 1. }, { 2, 2, 1. } } },
        { "a third filament on top, odd layers", { { 1, 2, 1., 12., 3 }, { 3, 3, 1. }, { 2, 2, 1. } } },
        // A part between two that use the other nozzle: that nozzle is heated in its blocks.
        { "one filament, another nozzle, then two", { { 3, 3, 1. }, { 2, 2, 1. }, { 1, 2, 1. } } },
        { "one filament, another nozzle, then two, taller parts", { { 1, 1, 2. }, { 2, 2, 2. }, { 2, 3, 2. } } },
        { "three filaments, taller parts", { { 1, 2, 3. }, { 2, 3, 4. }, { 3, 3, 5. } } },
        { "a third filament on top, a larger part", { { 1, 2, 1., 25., 3 }, { 3, 3, 1. }, { 2, 2, 1. } } },
    };
    for (const char *printer : { "H2D", "H2C" })
        for (const auto &[name, parts] : plates)
            DYNAMIC_SECTION(printer << ", " << name)
            {
                const NozzlePlate plate{ printer, { 1, 2, 1 }, true, false };
                check_nozzle_temperatures(slice_nozzle_parts(parts, plate), parts.size(), plate);
            }
}

TEST_CASE("Skipping a part of a Bambu plate leaves the parts with their own nozzle temperature and the others theirs", "[ToolChangeSkip][BambuPreCool][ObjectFilamentOverrides]")
{
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 1.6, 20. }, { 2, 2, 1.6, 20. }, { 1, 1, 1.6, 20. } } },
        { "two filaments in every part", { { 1, 2, 1.2 }, { 2, 1, 1. }, { 1, 2, 1. } } },
        { "a third filament on top", { { 1, 2, 1.2, 12., 3 }, { 3, 3, 1. }, { 2, 2, 1. } } },
        // By object: the first part's tool ordering starts with another filament than the start G-code loads.
        { "two filaments, odd layers, then one each", { { 1, 2, 1. }, { 2, 2, 1. }, { 1, 1, 1. } } },
        // Filament 3 prints the second part only: it has no change of its own, but shares its nozzle with filament 1.
        { "a third filament in the second part only", { { 1, 1, 1. }, { 2, 3, 1. }, { 1, 2, 1. } } },
    };
    const std::vector<std::vector<int>> all_deltas = { { 10, 0, -10 }, { 0, 10, 0 }, { 10, 10, 0 } };
    for (const char *printer : { "X1C", "H2D", "H2C" })
        for (const auto &[name, plain] : plates)
            for (int mode = 0; mode < 3; ++mode)
                DYNAMIC_SECTION(printer << (mode == 0 ? ", by layer, " : mode == 1 ? ", by layer with a prime tower, " : ", by object, ") << name)
                {
                    const bool        one_nozzle = std::string(printer) == "X1C";
                    const NozzlePlate plate{ printer, one_nozzle ? std::vector<int>{ 2, 2, 2 } : std::vector<int>{ 1, 2, 1 }, mode == 2, mode == 1 };
                    const std::string without = slice_nozzle_parts(plain, plate);
                    for (const std::vector<int> &deltas : all_deltas) {
                        INFO("deltas " << deltas[0] << " " << deltas[1] << " " << deltas[2]);
                        std::vector<NozzlePart> parts = plain;
                        for (size_t i = 0; i < parts.size(); ++i)
                            if (deltas[i] != 0)
                                parts[i].overrides.set_deserialize_strict({ { "obj_nozzle_temperature_delta", deltas[i] }, { "obj_temperature_change_in_layers", "1" } });
                        const std::string gcode = slice_nozzle_parts(parts, plate);
                        check_own_temperatures(gcode, without, deltas, plate, plate.by_object);
                        check_nozzle_temperatures(gcode, parts.size(), plate);
                    }
                }
}

TEST_CASE("A part's own nozzle temperature is on top of the first layer's when the other layers have 0", "[BambuPreCool][ObjectFilamentOverrides][slow]")
{
    // "Other layers" of 0 keeps the first layer's temperature. The print has to be the one with that temperature typed in, the
    // pre-heats of the idle nozzle included. Every filament has a part's change here: by object the second part's, by layer the
    // same one in every part (it then goes for the whole plate).
    const auto commands = [](const std::string &gcode) {
        std::vector<std::string> out;
        std::istringstream       in(gcode);
        bool                     started = false; // the shipped start G-code reads nozzle_temperature by itself
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            // The X1C's start G-code has no end marker.
            started |= line.rfind("; MACHINE_START_GCODE_END", 0) == 0 || line.rfind("; CHANGE_LAYER", 0) == 0;
            if (started && !line.empty() && line[0] != ';')
                out.push_back(line);
        }
        return out;
    };
    for (const char *printer : { "X1C", "H2D", "H2C", "H3C" })
        for (int mode = 0; mode < 4; ++mode)
            DYNAMIC_SECTION(printer << (mode == 0 ? ", by layer" : mode == 1 ? ", by layer with a prime tower" : mode == 2 ? ", by object" : ", by object, a tower for each part"))
            {
                NozzlePlate plate{ printer, std::string(printer).rfind("H2", 0) == 0 ? std::vector<int>{ 1, 2 } : std::vector<int>{ 2, 2 }, mode >= 2, mode == 1 };
                plate.object_towers = mode == 3;
                std::vector<NozzlePart> parts{ { 1, 2, 1.2 }, { 2, 1, 1. }, { 1, 2, 1. } };
                for (size_t i = 0; i < parts.size(); ++i)
                    if (mode < 2 || i == 1)
                        parts[i].overrides.set_deserialize_strict({ { "obj_nozzle_temperature_delta", 10 } });
                plate.other_layers                   = 220; // as the preset's first layer
                const std::vector<std::string> typed = commands(slice_nozzle_parts(parts, plate));
                plate.other_layers                   = 0;
                const std::vector<std::string> zero  = commands(slice_nozzle_parts(parts, plate));
                REQUIRE(typed.size() > 1000);
                CHECK(std::any_of(typed.begin(), typed.end(), [](const std::string &l) { return l.rfind("M10", 0) == 0 && l.find("S230") != std::string::npos; }));
                size_t i = 0;
                while (i < zero.size() && i < typed.size() && zero[i] == typed[i])
                    ++i;
                INFO("command " << i << ": \"" << (i < zero.size() ? zero[i] : "") << "\" instead of \"" << (i < typed.size() ? typed[i] : "") << "\"");
                CHECK(i == typed.size());
                CHECK(zero.size() == typed.size());
            }
}

TEST_CASE("One object on a plate for two nozzles: no temperature is set twice", "[ToolChangeSkip][BambuPreCool]")
{
    // Nothing is left to print when it is skipped: its G-code stays as it was.
    const NozzlePlate plate{ "H2D", { 1, 2 } };
    size_t            unchanged = 0;
    const auto        lines     = read_lines(slice_nozzle_parts({ { 1, 2, 1.6, 20. } }, plate));
    CHECK(std::count_if(lines.begin(), lines.end(), [](const auto &l) { return l.text.rfind("M632", 0) == 0; }) > 0);
    CHECK(!run_nozzles(lines, "", plate, 1, false, &unchanged).empty());
    CHECK(unchanged == 0);
}

TEST_CASE("Skipping a part of a Bambu plate leaves the other parts their fans", "[ToolChangeSkip][Fan]")
{
    // Tall enough for sparse infill with a bridge over it, which raises the part fan inside a part's block.
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 2.4 }, { 2, 2, 3. }, { 1, 1, 2. } } },
        { "two filaments in some parts", { { 1, 2, 2.4 }, { 2, 2, 3. }, { 1, 1, 2. } } },
        { "one filament", { { 1, 1, 2.4 }, { 1, 1, 3. }, { 1, 1, 2. } } },
    };
    for (const char *printer : { "X1C", "P2S", "H2D", "H3C" })
        for (const auto &[name, parts] : plates)
            for (int mode = 0; mode < 3; ++mode)
                DYNAMIC_SECTION(printer << (mode == 0 ? ", by layer, " : mode == 1 ? ", by layer with a prime tower, " : ", by object, ") << name)
                {
                    NozzlePlate plate{ printer, { 1, std::string(printer) == "H2D" ? 2 : 1 }, mode == 2, mode == 1 };
                    plate.second_abs = true;
                    check_fans(slice_nozzle_parts(parts, plate), parts.size());
                }
}

TEST_CASE("Skipping a part of a Bambu plate leaves the parts with their own fan speeds and the others theirs", "[ToolChangeSkip][Fan][ObjectFilamentOverrides]")
{
    // The speeds of a fan (part fan "1", auxiliary fan "2") while a part prints.
    const auto speeds_of = [](const std::vector<FanState> &states, const std::string &part, const std::string &fan) {
        std::set<int> out;
        for (const FanState &x : states)
            if (auto it = x.fans.find(fan); x.part == part && it != x.fans.end())
                out.insert(it->second);
        return out;
    };
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 2.4 }, { 2, 2, 3. }, { 1, 1, 2. } } },
        { "two filaments in some parts", { { 1, 2, 2.4 }, { 2, 2, 3. }, { 1, 1, 2. } } },
    };
    for (const char *printer : { "X1C", "P2S", "H2D", "H3C" })
        for (const auto &[name, plain] : plates)
            for (int mode = 0; mode < 3; ++mode)
                DYNAMIC_SECTION(printer << (mode == 0 ? ", by layer, " : mode == 1 ? ", by layer with a prime tower, " : ", by object, ") << name)
                {
                    std::vector<NozzlePart> parts = plain;
                    // 22 % and 37 % are no speed of the filaments: 56 and 94 of 255. The third part keeps the filament's.
                    parts[0].overrides.set_deserialize_strict({ { "obj_additional_cooling_fan_speed", "22" }, { "obj_fan_min_speed", "37" }, { "obj_fan_max_speed", "37" } });
                    parts[1].overrides.set_deserialize_strict({ { "obj_fan_max_speed", "51" }, { "obj_fan_min_speed", "51" } });
                    NozzlePlate plate{ printer, { 1, std::string(printer) == "H2D" ? 2 : 1 }, mode == 2, mode == 1 };
                    plate.second_abs        = true;
                    const std::string gcode = slice_nozzle_parts(parts, plate);
                    const auto        full  = run_fans(read_lines(gcode), "");
                    CHECK(speeds_of(full, PART_NAMES[0], "1").count(int(255. * 0.37)) == 1);
                    CHECK(speeds_of(full, PART_NAMES[1], "1").count(int(255. * 0.51)) == 1);
                    for (const char *part : { PART_NAMES[1], PART_NAMES[2] }) {
                        CHECK(speeds_of(full, part, "1").count(int(255. * 0.37)) == 0);
                        CHECK(speeds_of(full, part, "2").count(int(255. * 0.22)) == 0);
                    }
                    CHECK(speeds_of(full, PART_NAMES[0], "1").count(int(255. * 0.51)) == 0);
                    CHECK(speeds_of(full, PART_NAMES[2], "1").count(int(255. * 0.51)) == 0);
                    if (const std::set<int> aux = speeds_of(full, PART_NAMES[0], "2"); std::any_of(aux.begin(), aux.end(), [](int s) { return s > 0; }))
                        CHECK(aux.count(int(255. * 0.22)) == 1);
                    check_fans(gcode, parts.size());
                }
}

TEST_CASE("Only a fan that an object's label blocks change is set again, before the next extrusion of another object", "[ToolChangeSkip][Fan]")
{
    using Lines      = std::vector<std::string>;
    const auto added = [](ObjectBlockFans &fans, const Lines &lines) {
        Lines out;
        for (const std::string &line : lines)
            for (const std::string &fan_line : fans.lines_before(line))
                out.push_back(fan_line);
        return out;
    };
    const std::string a = "M624 AQAAAAAAAAA=\n", b = "M624 AgAAAAAAAAA=\n", end = "M625\r\n", extrude = "G1 X1 Y1 E.5\n";
    ObjectBlockFans   fans;
    CHECK(added(fans, { "M106 S100\n", "M106 P2 S50 ; aux\n", extrude }).empty());
    // Raised and set back, or written again at the same speed (M106 is M106 P1): nothing to do.
    CHECK(added(fans, { a, "M106 S255\n", extrude, "M106 P1 S100\n", "M106 P2 S50\n", end, b, end, extrude }).empty());
    // Changed: the last speed, of that fan only, before the next object or an extrusion outside the blocks.
    CHECK(added(fans, { a, "M106 S255\n", "M106 S80\n", end, "G1 X5 Y5 F60000\n", "G1 E-.8 F1800\n" }).empty());
    CHECK(added(fans, { b }) == Lines{ "M106 P1 S80\n" });
    CHECK(added(fans, { "M107\n", "M106 P3 S10\n", end }).empty());
    CHECK(added(fans, { extrude }) == Lines{ "M106 P1 S0\n", "M106 P3 S10\n" });
    CHECK(added(fans, { extrude, a, end, b, end }).empty());
    // The object's next block is dropped with it. It undoes the change, but may be the first one dropped.
    CHECK(added(fans, { a, "M106 S70\n", end, a, "M106 S0\n", end }).empty());
    CHECK(added(fans, { b, end }) == Lines{ "M106 P1 S0\n" });
    // Set outside the blocks before anything prints: nothing to do. Inside a filament change it does not count.
    CHECK(added(fans, { a, "M106 S70\n", end, "M106 S60\n", b, end }).empty());
    CHECK(added(fans, { a, "M106 S70\n", end, "M620 S1A\n", "M106 S0\n", "M621 S1A\n", b, end }) == Lines{ "M106 P1 S0\n" });
    // Lines that only some printers run, and comments.
    CHECK(added(fans, { a, "M622 J1\n", "M106 S1\n", "M623\n", "; M106 S2\n", end, b, end }).empty());
}

namespace {

// The printers with a hotend rack (H3C, P3C): a hotend per filament. M104 I<filament> names one, M104 without I is for the
// one that prints. The targets at every extrusion of a part, the lines of `skipped`'s blocks dropped as in run(). repeated: counts
// the slicer's timed pre-heats ("N0 W") that follow another one of that hotend at the same temperature.
struct HotendState
{
    std::string        part;
    int                tool;
    std::map<int, int> targets; // by filament
};

std::vector<HotendState> run_hotends(const std::vector<Line> &lines, const std::string &skipped, int filaments, int from_block = 1,
                                     bool ignore_loaded = false, size_t *repeated = nullptr)
{
    std::vector<HotendState> out;
    std::map<int, int>       targets, pre_heated;
    int                      tool     = -1;
    bool                     ignoring = false;
    for (const Line &l : lines) {
        if (!skipped.empty() && l.block == skipped && l.block_no >= from_block)
            continue;
        if (ignore_loaded && l.text.rfind("M620 S", 0) == 0)
            ignoring = std::atoi(l.text.c_str() + 6) == tool;
        if (ignoring) {
            ignoring = l.text.rfind("M621", 0) != 0;
            continue;
        }
        if (l.text[0] == 'T' && is_tool_change_line(l.text)) {
            if (const int t = std::atoi(l.text.c_str() + 1); t < filaments)
                tool = t;
            continue;
        }
        std::istringstream words(l.text);
        std::string        command, w;
        words >> command;
        if (command == "M104" || command == "M109") {
            int  filament = tool, temperature = -1;
            bool pre_heat = false;
            while (words >> w) {
                if (w[0] == 'I')
                    filament = std::atoi(w.c_str() + 1);
                else if (w[0] == 'S')
                    temperature = std::atoi(w.c_str() + 1);
                else if (w == "W")
                    pre_heat = true;
            }
            if (temperature >= 0) {
                if (repeated != nullptr && pre_heat && pre_heated.count(filament) > 0 && pre_heated[filament] == temperature)
                    ++*repeated;
                pre_heated.erase(filament);
                if (pre_heat)
                    pre_heated[filament] = temperature;
                targets[filament] = temperature;
            }
        } else if (command == "G1" || command == "G2" || command == "G3") {
            bool   xy = false;
            double e  = 0.;
            while (words >> w) {
                xy |= w[0] == 'X' || w[0] == 'Y';
                if (w[0] == 'E')
                    e = std::atof(w.c_str() + 1);
            }
            if (xy && e > 0. && !l.part.empty())
                out.push_back({ l.part, tool, targets });
        }
    }
    return out;
}

// Whichever part is skipped, from whichever of its blocks: the hotend that prints has the target of the complete print. By
// layer the idle ones too.
void check_hotend_temperatures(const std::string &gcode, size_t parts, const NozzlePlate &plate, int filaments)
{
    const std::vector<Line>        lines = read_lines(gcode);
    const std::vector<HotendState> full  = run_hotends(lines, "", filaments);
    std::map<std::string, int>     blocks;
    size_t                         pre_heats_in_blocks = 0;
    for (const Line &l : lines)
        if (!l.block.empty()) {
            blocks[l.block] = l.block_no;
            pre_heats_in_blocks += l.text.rfind("M104 I", 0) == 0 && l.text.find(" N0 W") != std::string::npos ? 1 : 0;
        }
    REQUIRE(blocks.size() == parts);
    REQUIRE(!full.empty());
    // By layer there is something to lose.
    if (!plate.by_object)
        CHECK(pre_heats_in_blocks > 0);

    for (size_t i = 0; i < parts; ++i) {
        const std::string        skipped = PART_NAMES[i];
        const int                last    = blocks[skipped];
        std::vector<HotendState> expected;
        std::copy_if(full.begin(), full.end(), std::back_inserter(expected), [&](const HotendState &x) { return x.part != skipped; });
        for (int from_block : std::set<int>{ 1, std::min(2, last), (last + 1) / 2, std::max(1, last - 1), last })
            for (bool ignore_loaded : { false, true }) {
                INFO("skipping '" << skipped << "' from its block " << from_block << " of " << last << (ignore_loaded ? ", loaded filament ignored" : ""));
                std::vector<HotendState> left = run_hotends(lines, skipped, filaments, from_block, ignore_loaded);
                left.erase(std::remove_if(left.begin(), left.end(), [&](const HotendState &x) { return x.part == skipped; }), left.end());
                REQUIRE(left.size() == expected.size());
                size_t wrong_tool = 0, wrong_printing = 0, wrong_idle = 0;
                for (size_t x = 0; x < left.size(); ++x) {
                    const HotendState &a = left[x], &b = expected[x];
                    const auto         ta = a.targets.find(b.tool), tb = b.targets.find(b.tool);
                    const bool         same = (ta == a.targets.end() ? -1 : ta->second) == (tb == b.targets.end() ? -1 : tb->second);
                    wrong_tool += a.tool != b.tool ? 1 : 0;
                    wrong_printing += same ? 0 : 1;
                    wrong_idle += same && a.targets != b.targets ? 1 : 0;
                }
                CHECK(wrong_tool == 0);
                CHECK(wrong_printing == 0);
                // By object the skipped part's own pre-cools are dropped with its changes.
                if (!plate.by_object)
                    CHECK(wrong_idle == 0);
            }
    }
}

} // namespace

TEST_CASE("Skipping a part of a plate for a hotend rack leaves the hotends their temperatures", "[ToolChangeSkip][BambuPreCool]")
{
    // With a prime tower no line but the pre-heat sets the temperature of the hotend that is taken next.
    const std::vector<std::pair<const char *, std::vector<NozzlePart>>> plates = {
        { "one filament each", { { 1, 1, 1.6, 20. }, { 2, 2, 1.6, 20. }, { 1, 1, 1.6, 20. } } },
        { "two filaments in some parts", { { 1, 2, 1.6, 20. }, { 2, 2, 1.6 }, { 1, 1, 1.6, 20. } } },
        { "three filaments", { { 1, 2, 1.6, 20. }, { 3, 1, 1.6, 20. }, { 2, 3, 1.6, 20. } } },
    };
    for (const char *printer : { "H3C", "P3C" })
        for (const auto &[name, parts] : plates)
            for (int mode = 0; mode < 3; ++mode)
                DYNAMIC_SECTION(printer << (mode == 0 ? ", by layer, " : mode == 1 ? ", by layer with a prime tower, " : ", by object, ") << name)
                {
                    const int         filaments = std::string(name) == "three filaments" ? 3 : 2;
                    const NozzlePlate plate{ printer, std::vector<int>(size_t(filaments), 1), mode == 2, mode == 1 };
                    check_hotend_temperatures(slice_nozzle_parts(parts, plate), parts.size(), plate, filaments);
                }
}

TEST_CASE("One object on a plate for a hotend rack: no pre-heat is repeated", "[ToolChangeSkip][BambuPreCool]")
{
    for (const char *printer : { "H3C", "P3C" })
        for (bool tower : { false, true })
            DYNAMIC_SECTION(printer << (tower ? ", prime tower" : ", no tower"))
            {
                size_t     repeated = 0;
                const auto lines    = read_lines(slice_nozzle_parts({ { 1, 2, 1.6, 20. } }, { printer, { 1, 1 }, false, tower }));
                CHECK(std::count_if(lines.begin(), lines.end(), [](const auto &l) { return l.text.rfind("M632", 0) == 0; }) > 0);
                CHECK(!run_hotends(lines, "", 2, 1, false, &repeated).empty());
                CHECK(repeated == 0);
            }
}
