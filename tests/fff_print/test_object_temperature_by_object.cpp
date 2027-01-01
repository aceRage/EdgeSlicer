#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;

// Print by object, one object with its own nozzle temperature change, sliced with the shipped printers' own G-code. In
// the object's block every temperature the printer is told has to be the object's: the block reads like the same block of
// a plate whose filaments are set to those temperatures.

namespace {

struct ShippedMachine
{
    const char *name;
    const char *vendor;
    const char *printer;
    const char *process;
    const char *filament_1;
    const char *filament_2;
    bool        bambu;
};

const ShippedMachine MACHINES[] = {
    // {temperature[next_extruder]} in the change G-code.
    { "U1", "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle", "Generic PETG @U1 0.4 nozzle", false },
    // [nozzle_temperature] in the filament start G-code.
    { "K2", "Creality", "Creality K2 0.4 nozzle", "0.20mm Standard @Creality K2 0.4 nozzle", "CR-PLA @K2-all", "CR-PETG @K2-all", false },
    { "K1C", "Creality", "Creality K1C 0.4 nozzle", "0.20mm Standard @Creality K1C", "Creality Generic PLA @K1-all", "Creality Generic PETG @K1-all", false },
    { "SPARKX i7", "Creality", "Creality SPARKX i7 0.4 nozzle", "0.20mm Standard @Creality SPARKX i7 0.4 nozzle", "CR-PLA @SPARKX i7-all", "CR-PETG @SPARKX i7-all", false },
    { "Voron", "Voron", "Voron 2.4 350 0.4 nozzle", "0.20mm Standard @Voron", "Generic PLA @System", "Generic PETG @System", false },
    { "X1C", "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C", "Bambu PETG HF @BBL X1C", true },
    { "A1", "BBL", "Bambu Lab A1 0.4 nozzle", "0.20mm Standard @BBL A1", "Bambu PLA Basic @BBL A1", "Bambu PETG HF @BBL A1", true },
    { "H2D", "BBL", "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D", "Bambu PETG HF @BBL H2D 0.4 nozzle", true },
    { "H2C", "BBL", "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C", "Bambu PETG HF @BBL H2C", true },
    // {nozzle_temperature[next_filament_id]} in the change G-code.
    { "H3C", "BBL", "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C", "Bambu PETG HF @BBL H3C", true },
    { "P3C", "BBL", "Bambu Lab P3C 0.4 nozzle", "0.20mm Standard @BBL P3C", "Bambu PLA Basic @BBL P3C", "Bambu PETG HF @BBL P3C", true },
};

constexpr int CHANGE = 7;
const char *const END_OF_PRINT = "; TEST_END_OF_PRINT";

DynamicPrintConfig machine_config(const ShippedMachine &m, bool tower)
{
    PresetBundle &bundle = Test::vendor_bundle(m.vendor);
    REQUIRE(bundle.printers.select_preset_by_name(m.printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(m.process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(m.filament_1, true));
    bundle.filament_presets = { m.filament_1 };
    bundle.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    bundle.filament_presets = { m.filament_1, m.filament_2 };
    DynamicPrintConfig config = bundle.full_config_secure();
    config.set_deserialize_strict({ { "print_sequence", "by object" }, { "extruder_clearance_radius", "20" }, { "enable_support", "0" },
                                    { "enable_prime_tower", tower ? "1" : "0" }, { "prime_tower_per_object", tower ? "1" : "0" },
                                    { "prime_tower_width", "20" }, { "brim_type", "no_brim" }, { "skirt_loops", "0" }, { "gcode_label_objects", "1" } });
    config.set_key_value("machine_end_gcode", new ConfigOptionString(std::string(END_OF_PRINT) + "\n"));
    if (config.option<ConfigOptionFloats>("nozzle_diameter")->values.size() == 2)
        config.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" } });
    return config;
}

// Every filament `change` degrees higher.
void heat_filaments(DynamicPrintConfig &config, int change)
{
    for (const char *key : { "nozzle_temperature", "nozzle_temperature_initial_layer" })
        for (int &t : config.option<ConfigOptionInts>(key)->values)
            t += change;
}

struct Command
{
    std::string text; // without its comment
    int         temperature = -1; // M104 / M109
    // A tool put down whose next use is at another temperature. Its standby temperature is written then, whereas one that is
    // needed again soon at the same temperature stays hot.
    bool        before_change = false;
    bool        timed_cooling = false; // the idle nozzle's cooling, as deep as the time until its next use allows
};

struct Block
{
    std::vector<Command>  commands; // the lines that set or name a nozzle temperature
    std::set<std::string> distinct;
};

struct Sliced
{
    std::string                  gcode;
    size_t                       towers = 0;
    // Preheat lines for the tool that is printing, with the object it prints.
    std::vector<std::pair<std::string, std::string>> while_printing;
    std::map<std::string, Block> blocks; // per object: from the end of the object printed before to its own
};

bool names_a_temperature(const std::string &line)
{
    for (const char *prefix : { "M104 ", "M109 ", "M620.10 ", "M620.15 ", "M632 ", "M633 " })
        if (line.rfind(prefix, 0) == 0)
            return true;
    return false;
}

Command read_command(const std::string &line)
{
    Command out;
    out.text = line.substr(0, line.find(';'));
    while (!out.text.empty() && out.text.back() == ' ')
        out.text.pop_back();
    if (out.text.rfind("M104 ", 0) == 0 || out.text.rfind("M109 ", 0) == 0)
        if (const size_t s = out.text.find(" S"); s != std::string::npos)
            out.temperature = std::atoi(out.text.c_str() + s + 2);
    out.timed_cooling = line.find("pre cooling") != std::string::npos;
    return out;
}

// Three copies of one shape in a row, both filaments in every layer; `changes`: the nozzle temperature change of each.
Sliced slice(const ShippedMachine &m, const DynamicPrintConfig &config, const std::vector<int> &changes)
{
    Model model;
    for (size_t i = 0; i < changes.size(); ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        TriangleMesh left(its_make_cube(8., 14., 1.2)), right(its_make_cube(8., 14., 1.2));
        right.translate(8.f, 0.f, 0.f);
        object->add_volume(left)->config.set("extruder", 1);
        object->add_volume(right)->config.set("extruder", 2);
        object->config.set("extruder", 1);
        if (changes[i] != 0)
            object->config.set("obj_nozzle_temperature_delta", changes[i]);
        object->add_instance()->set_offset(Vec3d(50. + 75. * double(i), 110., 0.));
        object->ensure_on_bed();
    }
    Print print;
    print.is_BBL_printer() = m.bambu;
    print.set_status_silent();
    print.apply(model, config);
    print.validate();
    Sliced out;
    out.gcode = Test::gcode(print);
    std::vector<std::string> order;
    for (const ByObjectBlock &block : print.by_object_plan().blocks) {
        order.push_back(block.instance->print_object->model_object()->name);
        out.towers += print.object_wipe_tower(block.instance) != nullptr;
    }
    REQUIRE(order.size() == changes.size());

    std::vector<std::string> lines;
    std::istringstream       in(out.gcode);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.emplace_back(line);
    }
    // A block starts where Z comes back to the first layer; its filament change is written before that.
    std::vector<size_t> starts, stops;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i] == ";Z:0.2" || lines[i] == "; Z_HEIGHT: 0.2" || lines[i] == ";Z:0.25" || lines[i] == "; Z_HEIGHT: 0.25") {
            size_t from = i;
            if (!starts.empty())
                while (from > 0 && lines[from].rfind("; stop printing", 0) != 0)
                    --from;
            REQUIRE((starts.empty() || from > starts.back()));
            if (!starts.empty())
                stops.push_back(from);
            starts.push_back(from);
        }
        if (lines[i] == END_OF_PRINT) {
            stops.push_back(i);
            break;
        }
    }
    REQUIRE(starts.size() == changes.size());
    REQUIRE(stops.size() == changes.size());
    auto change_of = [&](int b) { return changes[size_t(order[size_t(b)].back() - '0')]; };
    // An idle tool is preheated for its next use, which may be in the next object.
    std::vector<Block> blocks(starts.size());
    std::string        tool;
    for (size_t i = 0; i < stops.back(); ++i) {
        const std::string &line = lines[i];
        if (line.size() > 1 && line[0] == 'T' && std::isdigit((unsigned char) line[1]))
            tool = line.substr(0, line.find(' '));
        auto block_of = [&](size_t at) {
            size_t b = starts.size();
            while (b > 0 && at < starts[b - 1])
                --b;
            return b > 0 && at < stops[b - 1] ? int(b) - 1 : -1;
        };
        size_t at = i;
        if (const size_t preheat = line.find("; preheat T"); preheat != std::string::npos) {
            const std::string next = line.substr(preheat + 10, line.find(' ', preheat + 10) - preheat - 10);
            if (next == tool && block_of(i) >= 0)
                out.while_printing.emplace_back(order[size_t(block_of(i))], line);
            while (at < stops.back() && lines[at].substr(0, lines[at].find(' ')) != next)
                ++at;
        }
        const int b = block_of(at);
        if (b < 0 || !names_a_temperature(line))
            continue;
        blocks[size_t(b)].commands.push_back(read_command(line));
        if (line.find(";cooldown") != std::string::npos)
            if (const size_t t = line.find(" T"); t != std::string::npos) {
                const std::string down = line.substr(t + 1, line.find(' ', t + 1) - t - 1);
                size_t            next = i;
                while (next < stops.back() && lines[next].substr(0, lines[next].find(' ')) != down)
                    ++next;
                const int to = block_of(next);
                blocks[size_t(b)].commands.back().before_change = to >= 0 && change_of(to) != change_of(b);
            }
        blocks[size_t(b)].distinct.insert(blocks[size_t(b)].commands.back().text);
    }
    for (size_t b = 0; b < blocks.size(); ++b)
        out.blocks.emplace(order[b], std::move(blocks[b]));
    return out;
}

std::string list(const std::set<std::string> &lines)
{
    std::string out;
    for (const std::string &line : lines)
        out += "  " + line + "\n";
    return out;
}

// The lines of `block` that the same block of the plate with these filament temperatures does not have. Setting the nozzle
// to one of the `temperatures` once more is no other temperature (the wait for the object's first layer), nor is putting a
// tool down at `standby` degrees from one of them before it changes to another.
std::string foreign_lines(const Block &block, const Block &reference, const std::set<int> &temperatures, int standby)
{
    std::set<std::string> out;
    for (const Command &c : block.commands) {
        if (c.timed_cooling ? c.temperature < *temperatures.rbegin() :
                              reference.distinct.count(c.text) != 0 || temperatures.count(c.temperature) != 0 ||
                                  (c.before_change && temperatures.count(c.temperature - standby) != 0))
            continue;
        out.insert(c.text);
    }
    return list(out);
}

} // namespace

TEST_CASE("Print by object: an object's block names only the object's nozzle temperatures, with the shipped G-code",
          "[ObjectTemperatureByObject][ObjectFilamentOverrides][NozzleTemperature][slow]")
{
    const ShippedMachine m     = GENERATE(from_range(std::begin(MACHINES), std::end(MACHINES)));
    const bool           tower = GENERATE(false, true);
    DYNAMIC_SECTION(m.name << (tower ? ", a prime tower per object" : ", no prime tower"))
    {
        const DynamicPrintConfig config = machine_config(m, tower);
        DynamicPrintConfig       hot    = config;
        heat_filaments(hot, CHANGE);
        const int    standby = config.opt_int("standby_temperature_delta");
        const Sliced own     = slice(m, config, { 0, 0, 0 });
        const Sliced heated  = slice(m, hot, { 0, 0, 0 });
        if (!tower)
            CHECK(own.towers == 0);
        // The change of the first copy starts with the start G-code's temperatures: the tool changer only.
        for (const size_t copy : m.name == std::string("U1") ? std::vector<size_t>{ 1, 0 } : std::vector<size_t>{ 1 }) {
            std::vector<int> changes(3, 0);
            changes[copy]        = CHANGE;
            const Sliced changed = slice(m, config, changes);
            CHECK(changed.towers == own.towers);
            for (size_t i = 0; i < changes.size(); ++i) {
                const std::string name       = "cube" + std::to_string(i);
                const bool        is_changed = i == copy;
                const Block      &block      = changed.blocks.at(name);
                const Block      &reference  = (is_changed ? heated : own).blocks.at(name);
                std::set<int>     temperatures;
                for (const char *key : { "nozzle_temperature_initial_layer", "nozzle_temperature" })
                    for (int t : (is_changed ? hot : config).option<ConfigOptionInts>(key)->values)
                        temperatures.insert(t);
                const std::string foreign = foreign_lines(block, reference, temperatures, standby);
                std::string       first;
                for (size_t c = 0; c < std::min<size_t>(12, block.commands.size()); ++c)
                    first += "  " + block.commands[c].text + "\n";
                INFO("towers: " << own.towers << ", changed: cube" << copy);
                INFO(name << ", lines with another temperature:\n" << foreign << "its block has:\n" << list(block.distinct)
                          << "the reference:\n" << list(reference.distinct) << "its block starts with:\n" << first);
                CHECK(foreign.empty());
                // The tool that prints this object is not preheated to the next one's temperature.
                for (const auto &[object, line] : changed.while_printing)
                    if (object == name) {
                        INFO(line);
                        CHECK(temperatures.count(read_command(line).temperature) != 0);
                    }
                // Nothing of the plate with these temperatures is missing.
                CHECK(foreign_lines(reference, block, temperatures, standby).empty());
            }
        }
    }
}
