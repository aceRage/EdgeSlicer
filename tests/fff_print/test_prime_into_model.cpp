// Priming a tool changer's filament in the infill and support instead of on a prime tower (PrimeIntoModel.hpp). The plates
// are set up like a Snapmaker U1: four tools, no prime tower, a change G-code that has the printer prime a tool's first use.
// The G-code is read back per tool change: what the tool prints first, how much, and when it reaches a wall.

#include <catch2/catch.hpp>

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/MixedFilament.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/GCode/ToolOrdering.hpp"
#include "libslic3r/PrimeIntoModel.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::Contains;
using Catch::Matchers::WithinAbs;

namespace {

constexpr double PIM_HEIGHT = 5.;

struct PimAutoGenerateOff
{
    bool saved { MixedFilamentManager::auto_generate_enabled() };
    PimAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(false); }
    ~PimAutoGenerateOff() { MixedFilamentManager::set_auto_generate_enabled(saved); }
};

DynamicPrintConfig pim_config(std::initializer_list<ConfigBase::SetDeserializeItem> changes = {})
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(4);
    config.set_num_filaments(4);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4,0.4" },
        { "filament_diameter", "1.75,1.75,1.75,1.75" },
        { "filament_colour", "#FFFFFF;#000000;#FFFF00;#FF0000" },
        { "filament_type", "PLA;PLA;PLA;PLA" },
        { "nozzle_temperature", "220,220,220,220" },
        { "nozzle_temperature_initial_layer", "220,220,220,220" },
        { "nozzle_temperature_range_low", "190,190,190,190" },
        { "nozzle_temperature_range_high", "240,240,240,240" },
        { "single_extruder_multi_material", "0" },
        { "purge_in_prime_tower", "0" },
        { "enable_prime_tower", "0" },
        { "toolchange_prime_in_model", "1" },
        { "change_filament_gcode", "SM_PRINT_PREEXTRUDE_FILAMENT INDEX=[next_extruder]" },
        { "prime_volume", "8" },
        { "exclude_object", "0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "top_shell_thickness", "0" },
        { "bottom_shell_thickness", "0" },
        { "sparse_infill_density", "20%" },
        { "sparse_infill_pattern", "grid" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "layer_change_gcode", "G92 E0" },
        { "flush_into_infill", "1" },
        { "flush_into_support", "0" },
    });
    config.set_deserialize_strict(changes);
    return config;
}

ModelObject &pim_box(Model &model, double x, int filament, const Vec3d &size = Vec3d(20., 20., PIM_HEIGHT))
{
    ModelObject *object = model.add_object();
    object->name        = "box" + std::to_string(model.objects.size());
    object->add_volume(make_cube(size.x(), size.y(), size.z()));
    object->add_instance();
    object->center_around_origin();
    object->instances.front()->set_offset(Vec3d(x, 50., 0.));
    object->ensure_on_bed();
    object->config.set("extruder", filament);
    return *object;
}

// What a tool prints from its tool change to the next one.
struct PimVisit
{
    struct Line { std::string type; double volume; double x; double z; bool named; }; // named: a ";TYPE:" since the tool change
    int               tool = 0;
    bool              first_use = false;
    std::vector<Line> lines;

    double z() const { return lines.empty() ? 0. : lines.front().z; }
    // mm3 that comes out before the first wall or skin of any kind.
    double before_walls() const
    {
        static const std::set<std::string> hidden { "Sparse infill", "Internal solid infill", "Support", "Support interface", "Support transition",
                                                    "Skirt", "Brim" };
        double out = 0.;
        for (const Line &line : lines) {
            if (hidden.count(line.type) == 0)
                break;
            out += line.volume;
        }
        return out;
    }
};

struct PimSliced
{
    std::string           gcode;
    std::vector<PimVisit> visits;
    std::string           notice;

    // Those that need priming: not the start, not a tool's first use.
    std::vector<PimVisit> changes() const
    {
        std::vector<PimVisit> out;
        for (size_t i = 1; i < visits.size(); ++ i)
            if (! visits[i].first_use)
                out.push_back(visits[i]);
        return out;
    }
    size_t primed(double need) const
    {
        size_t out = 0;
        for (const PimVisit &visit : this->changes())
            out += visit.before_walls() > 0.98 * need;
        return out;
    }
};

std::string pim_notice(const Print &print)
{
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
        if (w.current && w.message_id == int(PrintStateBase::SlicingPrimeIntoModel))
            return w.message;
    return {};
}

PimSliced pim_slice(Print &print, Model &model, const DynamicPrintConfig &config)
{
    print.apply(model, config);
    const StringObjectException error = print.validate();
    INFO(error.string);
    REQUIRE(error.string.empty());

    PimSliced out;
    out.gcode = Test::gcode(print);
    out.notice = pim_notice(print);
    out.visits.emplace_back();
    std::set<int> used;
    std::string   type;
    bool          named = false;
    GCodeReader   reader;
    reader.apply_config(config);
    reader.parse_buffer(out.gcode, [&](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        std::string raw(line.raw());
        while (! raw.empty() && (raw.back() == ' ' || raw.back() == '\r'))
            raw.pop_back();
        if (raw.rfind(";TYPE:", 0) == 0) {
            type  = raw.substr(6);
            named = true;
        }
        else if (raw.size() > 1 && raw[0] == 'T' && std::isdigit(static_cast<unsigned char>(raw[1]))) {
            const int tool = std::atoi(raw.c_str() + 1);
            named = false;
            if (! out.visits.back().lines.empty())
                out.visits.emplace_back();
            out.visits.back().tool      = tool;
            out.visits.back().first_use = used.insert(tool).second;
        } else if (line.extruding(self) && line.dist_XY(self) > 0. && type != "Custom")
            out.visits.back().lines.push_back({ type, line.dist_E(self) * PI * 1.75 * 1.75 / 4., self.x(), self.z(), named });
    });
    return out;
}

// The moves only: without comments (the notes about priming) and the settings at the end.
std::string pim_moves(const std::string &gcode)
{
    std::string out;
    for (size_t begin = 0; begin < gcode.size();) {
        size_t end = gcode.find('\n', begin);
        if (end == std::string::npos)
            end = gcode.size();
        if (gcode[begin] != ';')
            out.append(gcode, begin, end - begin + 1);
        begin = end + 1;
    }
    return out;
}

// "; PRIME IN MODEL: filament N, X of Y mm3": N and X, in the order of the G-code.
std::vector<std::pair<int, double>> pim_measured(const std::string &gcode)
{
    static const std::string            tag = "; PRIME IN MODEL: filament ";
    std::vector<std::pair<int, double>> out;
    for (size_t pos = gcode.find(tag); pos != std::string::npos; pos = gcode.find(tag, pos + 1)) {
        int    filament = 0;
        double volume   = 0.;
        REQUIRE(std::sscanf(gcode.c_str() + pos + tag.size(), "%d, %lf of", &filament, &volume) == 2);
        out.emplace_back(filament, volume);
    }
    return out;
}

// How far each tool's filament is retracted while the G-code runs, in mm. With `skipped`, as on a printer told to skip that
// object: every move between the object's labels is left out, tool changes and all other lines stay.
struct PimRun
{
    struct Start { double retracted = 0.; };
    // By tool, layer and object: the first visible line there. What is missing in the nozzle when it starts.
    std::map<std::tuple<int, int, std::string>, Start> walls;
    // By tool: what came out in place, beyond the end of its retraction.
    std::map<int, double>                              blob;
    std::set<std::string>                              objects;
    double                                             worst = 0.; // the most that was missing at the start of any line
};

// `comments`: the blocks are read from the "; printing object" comments, for a slice without "Exclude objects". The object
// starts at the next travel, as the labels do (GCodeWriter::add_object_change_labels()).
PimRun pim_run(const std::string &gcode, const std::string &skipped = {}, bool comments = false)
{
    PimRun                out;
    std::string           object, next, type;
    int                   tool = -1, layer = 0;
    std::map<int, double> retracted;
    std::istringstream    in(gcode);
    for (std::string line; std::getline(in, line);) {
        while (! line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        const auto after = [&line](const char *tag) { return line.rfind(tag, 0) == 0 ? line.substr(std::strlen(tag)) : std::string(); };
        if (line == ";LAYER_CHANGE")
            ++ layer;
        else if (const std::string role = after(";TYPE:"); ! role.empty())
            type = role;
        else if (const std::string name = after("EXCLUDE_OBJECT_START NAME="); ! name.empty() && ! comments)
            object = name;
        else if (line.rfind("EXCLUDE_OBJECT_END", 0) == 0 && ! comments)
            object.clear();
        else if (const std::string comment = after("; printing object "); ! comment.empty() && comments)
            next = comment;
        else if (line.size() > 1 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
            tool = std::atoi(line.c_str() + 1);
        else if (line.rfind("G1 ", 0) == 0 && tool >= 0 && layer > 0) {
            bool   xy = false;
            double e  = 0.;
            std::istringstream words(line.substr(0, line.find(';')));
            for (std::string word; words >> word;)
                if (word[0] == 'X' || word[0] == 'Y')
                    xy = true;
                else if (word[0] == 'E')
                    e = std::stod(word.substr(1));
            if (comments && xy && e == 0. && ! next.empty())
                object = std::move(next), next.clear();
            if (! object.empty())
                out.objects.insert(object);
            if (! skipped.empty() && object == skipped)
                continue;
            if (retracted.count(tool) == 0)
                // The tool change expects a tool it did not use yet to be parked like the others.
                retracted[tool] = ! xy && e > 0. ? e : 0.;
            double &missing = retracted[tool];
            if (e < 0.)
                missing -= e;
            else if (e > 0.) {
                if (xy) {
                    static const std::set<std::string> hidden { "Sparse infill", "Internal solid infill", "Support", "Support interface",
                                                                "Skirt", "Brim" };
                    out.worst = std::max(out.worst, missing);
                    if (hidden.count(type) == 0)
                        out.walls.insert({ { tool, layer, object }, { missing } });
                } else if (e > missing)
                    out.blob[tool] += e - missing;
                missing = std::max(0., missing - e);
            }
        }
    }
    return out;
}

// Skips each object in turn, in the slice with priming and in the one without. Returns how many first lines of the objects
// that are left start with less filament in the nozzle, and how many tools press out more in place.
size_t pim_worse_when_skipped(const std::string &with, const std::string &without, bool comments = false)
{
    const PimRun all = pim_run(with, {}, comments);
    REQUIRE(all.objects.size() > 1);
    CHECK(pim_run(without, {}, comments).objects == all.objects);
    size_t worse = 0;
    for (const std::string &object : all.objects) {
        PimRun on = pim_run(with, object, comments), off = pim_run(without, object, comments);
        REQUIRE(! on.walls.empty());
        CHECK(on.walls.size() == off.walls.size());
        for (const auto &[line, start] : on.walls) {
            const auto it = off.walls.find(line);
            REQUIRE(it != off.walls.end());
            worse += start.retracted > it->second.retracted + 0.02;
        }
        for (const auto &[tool, blob] : on.blob)
            worse += blob > off.blob[tool] + 0.05;
    }
    return worse;
}

// A wide top on a thin foot: its support.
void pim_table(Model &model, double x, int filament)
{
    ModelObject &table = pim_box(model, x, filament, Vec3d(6., 6., 8.));
    TriangleMesh top   = make_cube(30., 30., 2.);
    top.translate(-15.f, -15.f, 4.f);
    table.add_volume(top);
    table.ensure_on_bed();
}

const std::vector<ConfigBase::SetDeserializeItem> PIM_SUPPORT { { "enable_support", "1" }, { "support_type", "normal(auto)" },
                                                                { "support_filament", "0" }, { "support_interface_filament", "0" } };

// Layers that have sparse infill, between the shells.
bool pim_between_shells(double z) { return z > 0.7 && z < PIM_HEIGHT - 0.7; }

} // namespace

TEST_CASE("Priming parts are taken in order and by size", "[PrimeIntoModel]")
{
    using Part = PrimingPart;
    // The smallest that is enough.
    CHECK(choose_priming_parts({ { Part::OwnInfill, 50. }, { Part::OwnInfill, 32. }, { Part::OwnInfill, 10. } }, 30.) == std::vector<size_t>{ 1 });
    // Else the largest, then the smallest that fills the rest.
    CHECK(choose_priming_parts({ { Part::OwnInfill, 5. }, { Part::OwnInfill, 20. }, { Part::OwnInfill, 12. } }, 30.) == std::vector<size_t>{ 1, 2 });
    // Support first, the own infill in front of the own walls last.
    CHECK(choose_priming_parts({ { Part::OwnBeforeWalls, 40. }, { Part::OtherInfill, 40. }, { Part::Support, 40. } }, 30.) == std::vector<size_t>{ 2 });
    CHECK(choose_priming_parts({ { Part::OwnBeforeWalls, 40. }, { Part::OtherInfill, 40. } }, 30.) == std::vector<size_t>{ 1 });
    CHECK(choose_priming_parts({ { Part::OwnBeforeWalls, 40. }, { Part::Support, 10. } }, 30.) == std::vector<size_t>{ 1, 0 });
    // A small patch of another tool's infill that the own infill makes needless.
    CHECK(choose_priming_parts({ { Part::OwnBeforeWalls, 40. }, { Part::OtherInfill, 4. } }, 30.) == std::vector<size_t>{ 0 });
    CHECK(choose_priming_parts({ { Part::OwnBeforeWalls, 27. }, { Part::OtherInfill, 4. } }, 30.) == std::vector<size_t>{ 1, 0 });
    // Too little in all: no colour in another tool's infill for nothing.
    CHECK(choose_priming_parts({ { Part::OtherInfill, 10. }, { Part::OwnBeforeWalls, 10. }, { Part::Support, 5. } }, 30.) == std::vector<size_t>{ 2, 1 });
    CHECK(choose_priming_parts({}, 30.).empty());
}

TEST_CASE("Filaments that may prime in each other's parts", "[PrimeIntoModel]")
{
    const auto pair = [](std::initializer_list<ConfigBase::SetDeserializeItem> changes) {
        PrintConfig config;
        config.apply(pim_config(changes), true);
        const bool ok = filaments_prime_each_other(config, 0, 1);
        CHECK(filaments_prime_each_other(config, 1, 0) == ok);
        return ok;
    };
    CHECK(pair({}));
    CHECK_FALSE(pair({ { "filament_type", "PLA;PETG;PLA;PLA" } }));
    CHECK_FALSE(pair({ { "filament_soluble", "0,1,0,0" } }));
    CHECK_FALSE(pair({ { "filament_is_support", "1,0,0,0" } }));
    // Both temperatures inside both ranges.
    CHECK(pair({ { "nozzle_temperature", "220,235,220,220" } }));
    CHECK_FALSE(pair({ { "nozzle_temperature", "220,245,220,220" } }));
    CHECK_FALSE(pair({ { "nozzle_temperature", "220,235,220,220" }, { "nozzle_temperature_range_high", "230,240,240,240" } }));
    CHECK(pair({ { "nozzle_temperature_range_low", "0,0,0,0" }, { "nozzle_temperature_range_high", "0,0,0,0" } }));
    CHECK_FALSE(pair({ { "nozzle_diameter", "0.4,0.6,0.4,0.4" } }));
}

TEST_CASE("Which plates prime in the model", "[PrimeIntoModel]")
{
    using Refusal = PrimeIntoModelState::Refusal;
    const auto state = [](std::initializer_list<ConfigBase::SetDeserializeItem> changes, int second = 2) {
        Print print;
        Model model;
        pim_box(model, 50., 1);
        pim_box(model, 90., second);
        print.apply(model, pim_config(changes));
        return prime_into_model_state(print);
    };
    CHECK(state({}).active());
    CHECK_FALSE(state({}).own_object_only);
    // With "Exclude objects" on it still works, in fewer places.
    CHECK(state({ { "exclude_object", "1" } }).active());
    CHECK(state({ { "exclude_object", "1" } }).own_object_only);
    // Not asked for, not needed, or not such a printer.
    CHECK_FALSE(state({ { "flush_into_infill", "0" } }).requested);
    // The support option is on by default: alone it asks for nothing.
    CHECK_FALSE(state({ { "flush_into_infill", "0" }, { "flush_into_support", "1" } }).requested);
    CHECK_FALSE(state({ { "flush_into_infill", "0" }, { "flush_into_support", "1" }, { "enable_support", "1" } }).requested);
    CHECK_FALSE(state({}, 1).requested);
    CHECK_FALSE(state({ { "enable_prime_tower", "1" } }).requested);
    CHECK_FALSE(state({ { "toolchange_prime_in_model", "0" } }).requested);
    CHECK_FALSE(state({ { "single_extruder_multi_material", "1" } }).requested);
    CHECK_FALSE(state({ { "prime_volume", "0" } }).requested);

    for (const auto &[key, value, refusal, word] : std::vector<std::tuple<std::string, std::string, Refusal, std::string>>{
             { "print_sequence", "by object", Refusal::ByObject, "by object" },
             { "spiral_mode", "1", Refusal::SpiralVase, "spiral vase" } }) {
        INFO(key);
        const PrimeIntoModelState refused = state({ { key, value } });
        CHECK(refused.refusal == refusal);
        CHECK_FALSE(refused.active());
        CHECK_THAT(prime_into_model_refusal_text(refused), Contains(word));
    }
    // Nobody asked, so nobody is told.
    CHECK(prime_into_model_refusal_text(state({ { "print_sequence", "by object" }, { "flush_into_infill", "0" }, { "flush_into_support", "1" },
                                                { "enable_support", "1" } })).empty());
}

TEST_CASE("Each tool primes in the infill before it prints a wall", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const PimSliced sliced = pim_slice(print, model, pim_config());
    CHECK_FALSE(print.has_wipe_tower());
    CHECK(sliced.gcode.find(";TYPE:Prime tower") == std::string::npos);

    const std::vector<PimVisit> changes = sliced.changes();
    REQUIRE(changes.size() > 20);
    for (const PimVisit &visit : changes) {
        INFO("z " << visit.z() << ", tool " << visit.tool);
        if (pim_between_shells(visit.z()))
            CHECK(visit.before_walls() > 0.98 * 8.);
    }
    // The solid layers have no such infill. The notice counts them, and the G-code says so at each.
    const size_t primed = sliced.primed(8.);
    REQUIRE(primed < changes.size());
    CHECK_THAT(sliced.notice, Contains(std::to_string(changes.size() - primed) + " of " + std::to_string(changes.size()) + " tool changes"));
    CHECK_THAT(sliced.gcode, Contains("; PRIME IN MODEL: filament 2"));
    CHECK_THAT(sliced.gcode, Contains(", not primed"));
}

TEST_CASE("A tool that may not use another's infill primes in its own, before its walls", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const PimSliced sliced = pim_slice(print, model, pim_config({ { "filament_type", "PLA;PETG;PLA;PLA" } }));
    for (const PimVisit &visit : sliced.changes()) {
        INFO("z " << visit.z() << ", tool " << visit.tool);
        if (pim_between_shells(visit.z()))
            CHECK(visit.before_walls() > 0.98 * 8.);
    }
    // PETG stays out of the PLA box, PLA out of the PETG box.
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines)
            CHECK((line.x < 70.) == (visit.tool == 0));
}

TEST_CASE("The same material goes behind another tool's finished walls", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const PimSliced sliced = pim_slice(print, model, pim_config());
    size_t other = 0;
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines)
            if ((line.x < 70.) != (visit.tool == 0)) {
                ++ other;
                CHECK(line.type == "Sparse infill");
            }
    CHECK(other > 0);
}

TEST_CASE("Nothing changes unless it acts", "[PrimeIntoModel]")
{
    const auto moves = [](std::initializer_list<ConfigBase::SetDeserializeItem> changes, std::string *notice = nullptr) {
        Print print;
        Model model;
        pim_box(model, 50., 1);
        pim_box(model, 90., 2);
        const PimSliced sliced = pim_slice(print, model, pim_config(changes));
        if (notice != nullptr)
            *notice = sliced.notice;
        return pim_moves(sliced.gcode);
    };
    std::string       notice;
    const std::string off = moves({ { "flush_into_infill", "0" } }, &notice);
    CHECK(notice.empty());
    // Another printer: as before, with no word about it.
    CHECK(moves({ { "toolchange_prime_in_model", "0" } }, &notice) == off);
    CHECK(notice.empty());
    CHECK(moves({}) != off);
    // Refused: printed as without the option, and said.
    const std::string by_object_off = moves({ { "flush_into_infill", "0" }, { "print_sequence", "by object" }, { "extruder_clearance_radius", "5" },
                                              { "extruder_clearance_height_to_rod", "50" } }, &notice);
    CHECK(notice.empty());
    CHECK(moves({ { "print_sequence", "by object" }, { "extruder_clearance_radius", "5" }, { "extruder_clearance_height_to_rod", "50" } }, &notice) ==
          by_object_off);
    CHECK_THAT(notice, Contains("by object"));
}

TEST_CASE("The support option alone changes nothing", "[PrimeIntoModel]")
{
    const auto moves = [](const char *printer, const char *infill, std::string *notice) {
        Print print;
        Model model;
        pim_table(model, 50., 1);
        pim_box(model, 95., 2, Vec3d(15., 15., 8.));
        DynamicPrintConfig config = pim_config({ { "toolchange_prime_in_model", printer }, { "flush_into_infill", infill }, { "flush_into_support", "1" } });
        for (const auto &item : PIM_SUPPORT)
            config.set_deserialize_strict({ item });
        const PimSliced sliced = pim_slice(print, model, config);
        *notice = sliced.notice;
        CHECK((sliced.gcode.find("PRIME IN MODEL") != std::string::npos) == (std::string(infill) == "1"));
        return pim_moves(sliced.gcode);
    };
    std::string       notice;
    const std::string other_printer = moves("0", "0", &notice);
    CHECK(moves("1", "0", &notice) == other_printer);
    CHECK(notice.empty());
    CHECK(moves("1", "1", &notice) != other_printer);
}

TEST_CASE("Only objects that allow it give their infill", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2).config.set("flush_into_infill", false);
    const PimSliced sliced = pim_slice(print, model, pim_config());
    size_t in_first = 0;
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines) {
            if (line.x > 70.)
                CHECK(visit.tool == 1);
            else
                in_first += visit.tool == 1;
        }
    CHECK(in_first > 0);
    // Where the first box is not ready to take it or the second one would have to, the change is reported.
    CHECK_FALSE(sliced.notice.empty());
}

TEST_CASE("No infill: every change is reported", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const PimSliced sliced = pim_slice(print, model, pim_config({ { "sparse_infill_density", "0%" } }));
    const std::string all  = std::to_string(sliced.changes().size());
    CHECK(sliced.primed(8.) == 0);
    CHECK_THAT(sliced.notice, Contains(all + " of " + all + " tool changes"));
}

TEST_CASE("Support takes the prime where there is no infill", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    // A second colour beside the table.
    pim_table(model, 50., 1);
    pim_box(model, 95., 2, Vec3d(15., 15., 8.));
    DynamicPrintConfig config = pim_config({ { "sparse_infill_density", "0%" }, { "flush_into_support", "1" }, { "prime_volume", "4" } });
    for (const auto &item : PIM_SUPPORT)
        config.set_deserialize_strict({ item });
    const PimSliced sliced = pim_slice(print, model, config);
    size_t in_support = 0;
    for (const PimVisit &visit : sliced.changes())
        in_support += ! visit.lines.empty() && visit.lines.front().type == "Support" && visit.before_walls() > 0.98 * 4.;
    CHECK(in_support > 10);
    // Never the interface.
    for (const PimVisit &visit : sliced.changes())
        if (! visit.lines.empty() && visit.before_walls() > 0.)
            CHECK(visit.lines.front().type != "Support interface");
}

TEST_CASE("Walls and infill in two filaments", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1).config.set("sparse_infill_filament", 2);
    const PimSliced sliced = pim_slice(print, model, pim_config());
    std::set<double> infill_layers, wall_layers;
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines) {
            // Each keeps its own filament: the infill is the second tool's only work.
            if (line.type == "Sparse infill") {
                CHECK(visit.tool == 1);
                infill_layers.insert(line.z);
            } else {
                CHECK(visit.tool == 0);
                wall_layers.insert(line.z);
            }
        }
    CHECK(infill_layers.size() > 10);
    CHECK(wall_layers.size() == 25);
    // The walls' tool finds no infill of its own.
    CHECK_FALSE(sliced.notice.empty());
}

TEST_CASE("The band behind light walls takes no prime", "[PrimeIntoModel][LightWallProtection]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const auto with_band = [&print]() {
        size_t out = 0;
        for (const PrintObject *object : print.objects())
            for (const Layer *layer : object->layers())
                for (const LayerRegion *layerm : layer->regions())
                    out += ! layerm->light_wall_band.empty();
        return out;
    };
    // Enough for a box with less infill left.
    const DynamicPrintConfig config = pim_config({ { "flush_light_wall_protection", "1" }, { "prime_volume", "6" } });
    const PimSliced          sliced = pim_slice(print, model, config);
    CHECK(with_band() > 10);
    size_t flushed = 0;
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines)
            if (line.x < 70. && visit.tool == 1) {
                CHECK(line.type == "Sparse infill");
                ++ flushed;
            }
    CHECK(flushed > 0);

    // Off, nothing is flushed into the infill: no band, and none left over from the slice before.
    DynamicPrintConfig refused = config;
    refused.set_deserialize_strict({ { "toolchange_prime_in_model", "0" } });
    const PimSliced again = pim_slice(print, model, refused);
    CHECK(with_band() == 0);
    for (const PimVisit &visit : again.visits)
        for (const PimVisit::Line &line : visit.lines)
            CHECK((line.x < 70.) == (visit.tool == 0));
    const PimSliced back = pim_slice(print, model, config);
    CHECK(with_band() > 10);
    CHECK(pim_moves(back.gcode) == pim_moves(sliced.gcode));
}

TEST_CASE("The plan follows settings that only the export reads otherwise", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const auto shared = [&](std::initializer_list<ConfigBase::SetDeserializeItem> changes) {
        size_t out = 0;
        for (const PimVisit &visit : pim_slice(print, model, pim_config(changes)).visits)
            for (const PimVisit::Line &line : visit.lines)
                out += (line.x < 70.) != (visit.tool == 0);
        return out;
    };
    CHECK(shared({}) > 0);
    CHECK(shared({ { "exclude_object", "1" } }) == 0);
    CHECK(shared({}) > 0);
    CHECK(shared({ { "nozzle_temperature_range_high", "219,240,240,240" } }) == 0);
    CHECK(shared({}) > 0);
}

TEST_CASE("Mixed filaments keep their colours", "[PrimeIntoModel]")
{
    const PimAutoGenerateOff auto_generate_off;
    const std::vector<std::string> colours{ "#FFFFFF", "#000000", "#FFFF00", "#FF0000" };
    MixedFilamentManager mgr;
    mgr.add_custom_filament(1, 3, 50, colours);
    mgr.mixed_filaments().back().enabled = true;
    const std::string definitions = mgr.serialize_custom_entries();
    for (const char *sublayer : { "0", "1" }) {
        INFO("mixed colour sublayer " << sublayer);
        // By layer, what each tool prints of the walls and skins.
        const auto colour = [&](const char *flush, size_t *primed) {
            Print print;
            Model model;
            pim_box(model, 50., 5);
            pim_box(model, 90., 2);
            const PimSliced sliced = pim_slice(print, model, pim_config({ { "mixed_filament_definitions", definitions }, { "flush_into_infill", flush },
                                                                          { "enable_mixed_color_sublayer", sublayer } }));
            std::set<std::tuple<int, int, bool, std::string>> out;
            for (const PimVisit &visit : sliced.visits)
                for (const PimVisit::Line &line : visit.lines)
                    if (line.type != "Sparse infill")
                        out.emplace(int(std::lround(line.z * 1000.)), visit.tool, line.x < 70., line.type);
            *primed = sliced.primed(8.);
            return out;
        };
        size_t primed_off = 0, primed_on = 0;
        CHECK(colour("1", &primed_on) == colour("0", &primed_off));
        CHECK(primed_off == 0);
        if (std::string(sublayer) == "0")
            CHECK(primed_on > 10);
    }
}

TEST_CASE("Excluded objects take no other object's prime along", "[PrimeIntoModel][ExcludeObject]")
{
    // What each plate prints, and the settings that go with it.
    struct Plate
    {
        const char                                   *name;
        std::function<void(Model &)>                  add;
        std::vector<ConfigBase::SetDeserializeItem>   settings;
        double                                        need = 8.;
    };
    std::vector<ConfigBase::SetDeserializeItem> support = PIM_SUPPORT;
    support.push_back({ "flush_into_support", "1" });
    support.push_back({ "prime_volume", "4" });
    const std::vector<Plate> plates {
        { "three boxes", [](Model &model) { pim_box(model, 50., 1); pim_box(model, 90., 2); pim_box(model, 130., 3); }, {} },
        { "copies", [](Model &model) {
              pim_box(model, 50., 1);
              ModelObject &twice = pim_box(model, 90., 2);
              twice.add_instance(*twice.instances.front())->set_offset(Vec3d(130., 50., twice.instances.front()->get_offset().z()));
          }, {} },
        { "two colours in one object", [](Model &model) {
              ModelObject &object = pim_box(model, 50., 1);
              ModelVolume *second = object.add_volume(make_cube(20., 20., PIM_HEIGHT));
              second->translate(10., -10., -PIM_HEIGHT / 2.); // the box is centered around its origin
              second->config.set("extruder", 2);
              pim_box(model, 110., 3);
          }, {} },
        { "support", [](Model &model) { pim_table(model, 50., 1); pim_box(model, 95., 2, Vec3d(15., 15., 8.)); pim_box(model, 130., 3); }, support, 4. },
    };
    for (const Plate &plate : plates) {
        INFO(plate.name);
        const auto slice = [&plate](const char *infill, const char *exclude) {
            Print print;
            Model model;
            plate.add(model);
            DynamicPrintConfig config = pim_config({ { "gcode_flavor", "klipper" }, { "gcode_label_objects", "1" },
                                                     { "retract_length_toolchange", "10,10,10,10" } });
            for (const auto &item : plate.settings)
                config.set_deserialize_strict({ item });
            config.set_deserialize_strict({ { "flush_into_infill", infill }, { "exclude_object", exclude } });
            return pim_slice(print, model, config);
        };
        const PimSliced off = slice("0", "1"), on = slice("1", "1");
        CHECK(pim_run(on.gcode).worst < 0.02);
        CHECK(pim_worse_when_skipped(on.gcode, off.gcode) == 0);
        CHECK(on.primed(plate.need) > off.primed(plate.need));
        // Support is the first tool's that the layer starts with; the next one may take it.
        if (std::string(plate.name) == "support") {
            const std::vector<PimVisit> changes = on.changes();
            CHECK(std::count_if(changes.begin(), changes.end(), [&plate](const PimVisit &visit) {
                return visit.lines.front().type == "Support" && visit.before_walls() > 0.98 * plate.need;
            }) > 5);
        }
        // The notice says why it is not more.
        const PimSliced free = slice("1", "0");
        CHECK(free.primed(plate.need) >= on.primed(plate.need));
        if (free.primed(plate.need) > on.primed(plate.need))
            CHECK_THAT(on.notice, Contains("Exclude objects"));
        CHECK_THAT(free.notice, ! Contains("Exclude objects"));
        // The check can fail: where a tool primes in any object, skipping that one would leave it retracted at its walls.
        if (std::string(plate.name) == "three boxes")
            CHECK(pim_worse_when_skipped(free.gcode, slice("0", "0").gcode, true) > 0);
    }
}

TEST_CASE("With objects to exclude, the plan follows a copy that moves", "[PrimeIntoModel][ExcludeObject]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    ModelObject &twice = pim_box(model, 90., 2);
    twice.add_instance(*twice.instances.front())->set_offset(Vec3d(130., 50., twice.instances.front()->get_offset().z()));
    const DynamicPrintConfig config = pim_config({ { "gcode_flavor", "klipper" }, { "exclude_object", "1" } });
    pim_slice(print, model, config);
    // The copies change places with the first box, so another one comes first.
    model.objects.front()->instances.front()->set_offset(Vec3d(170., 50., model.objects.front()->instances.front()->get_offset().z()));
    const PimSliced moved = pim_slice(print, model, config);
    Print           fresh;
    CHECK(pim_moves(pim_slice(fresh, model, config).gcode) == pim_moves(moved.gcode));
}

TEST_CASE("The plan takes the tools in the order of the export", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    pim_slice(print, model, pim_config());

    // On every layer the filament that is not loaded comes first in the list: the export starts with the loaded one.
    ToolOrdering ordering(print, (unsigned int) -1, false, true);
    unsigned int loaded = ordering.first_extruder();
    for (LayerTools &lt : ordering.layer_tools()) {
        REQUIRE(lt.extruders.size() == 2);
        REQUIRE_FALSE(lt.fixed_extruder_order);
        lt.extruders = { 1 - loaded, loaded };
        loaded       = lt.nominal_extruder_order(int(loaded)).back();
    }
    plan_prime_into_model(print, ordering);
    loaded        = ordering.first_extruder();
    size_t primed = 0;
    for (LayerTools &lt : ordering.layer_tools()) {
        INFO("z " << lt.print_z);
        CHECK(lt.wiping_extrusions().planned_priming(loaded) == 0.);
        loaded = 1 - loaded;
        primed += lt.wiping_extrusions().planned_priming(loaded) > 7.99;
    }
    CHECK(primed > 15);
}

TEST_CASE("A first use counts as primed only when its own change asks the printer", "[PrimeIntoModel]")
{
    // The first tool is the second one; the first tool comes in above it, in the middle of the print.
    const auto first_tool = [](const char *change, size_t *visits) {
        Print print;
        Model model;
        ModelObject &object = pim_box(model, 50., 2, Vec3d(20., 20., 2.4));
        ModelVolume *upper  = object.add_volume(make_cube(20., 20., 2.6));
        upper->translate(-10., -10., 1.2); // the box is centered around its origin
        upper->config.set("extruder", 1);
        pim_box(model, 90., 2);
        const PimSliced sliced = pim_slice(print, model, pim_config({ { "change_filament_gcode", change } }));
        REQUIRE(sliced.visits.front().tool == 1);
        *visits = std::count_if(sliced.visits.begin(), sliced.visits.end(), [](const PimVisit &visit) { return visit.tool == 0; });
        const auto measured = pim_measured(sliced.gcode);
        return size_t(std::count_if(measured.begin(), measured.end(), [](const auto &m) { return m.first == 1; }));
    };
    size_t visits = 0;
    CHECK(first_tool("SM_PRINT_PREEXTRUDE_FILAMENT INDEX=[next_extruder]", &visits) + 1 == visits);
    REQUIRE(visits > 5);
    CHECK(first_tool("{if next_extruder != 0}SM_PRINT_PREEXTRUDE_FILAMENT INDEX=[next_extruder]{endif}", &visits) == visits);
    CHECK(first_tool("; change", &visits) == visits);
}

TEST_CASE("What comes out before the first visible line is counted", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_table(model, 50., 1);
    pim_box(model, 95., 2, Vec3d(15., 15., 8.));
    // The support may not be given to another tool, but the tool that prints it prints it before its walls. No infill to prime in.
    DynamicPrintConfig config = pim_config({ { "sparse_infill_density", "0%" }, { "flush_into_support", "0" }, { "prime_volume", "4" }, { "draft_shield", "enabled" }, { "skirt_loops", "1" } });
    for (const auto &item : PIM_SUPPORT)
        config.set_deserialize_strict({ item });
    // The table first: its support comes before the box of the same tool.
    config.set_deserialize_strict({ { "support_filament", "2" }, { "support_interface_filament", "2" }, { "print_order", "as_obj_list" } });
    const PimSliced             sliced   = pim_slice(print, model, config);
    std::vector<PimVisit>       changes  = sliced.changes();
    // A tool that prints only support on the layer shows nothing.
    changes.erase(std::remove_if(changes.begin(), changes.end(), [](const PimVisit &visit) {
        return std::all_of(visit.lines.begin(), visit.lines.end(), [](const PimVisit::Line &line) { return line.type.rfind("Support", 0) == 0; });
    }), changes.end());
    const auto                  measured = pim_measured(sliced.gcode);
    REQUIRE(changes.size() == measured.size());
    size_t by_support = 0;
    for (size_t i = 0; i < changes.size(); ++ i) {
        INFO("z " << changes[i].z() << ", tool " << changes[i].tool);
        CHECK(measured[i].first == changes[i].tool + 1);
        CHECK_THAT(measured[i].second, WithinAbs(changes[i].before_walls(), 0.3));
        by_support += changes[i].lines.front().type == "Support" && changes[i].before_walls() > 4.;
    }
    CHECK(by_support > 5);
    const size_t missed = std::count_if(changes.begin(), changes.end(), [](const PimVisit &visit) { return visit.before_walls() < 0.98 * 4.; });
    if (missed > 0)
        CHECK_THAT(sliced.notice, Contains(std::to_string(missed) + " of "));
}

TEST_CASE("Every tool names its first line", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    for (const char *exclude : { "0", "1" }) {
        const PimSliced sliced = pim_slice(print, model, pim_config({ { "exclude_object", exclude } }));
        for (const PimVisit &visit : sliced.changes()) {
            INFO("z " << visit.z() << ", tool " << visit.tool);
            CHECK(visit.lines.front().named);
        }
    }
}

TEST_CASE("Infill first: no tool prints another's infill", "[PrimeIntoModel]")
{
    Print print;
    Model model;
    pim_box(model, 50., 1);
    pim_box(model, 90., 2);
    const PimSliced sliced = pim_slice(print, model, pim_config({ { "is_infill_first", "1" } }));
    for (const PimVisit &visit : sliced.visits)
        for (const PimVisit::Line &line : visit.lines)
            CHECK((line.x < 70.) == (visit.tool == 0));
    for (const PimVisit &visit : sliced.changes()) {
        INFO("z " << visit.z() << ", tool " << visit.tool);
        if (pim_between_shells(visit.z()))
            CHECK(visit.before_walls() > 0.98 * 8.);
    }
}

TEST_CASE("Each tool gets back what it retracted", "[PrimeIntoModel]")
{
    const auto check = [](const char *name, std::initializer_list<ConfigBase::SetDeserializeItem> changes) {
        INFO(name);
        Print print;
        Model model;
        pim_box(model, 50., 1);
        ModelObject &twice = pim_box(model, 90., 2);
        twice.add_instance(*twice.instances.front())->set_offset(Vec3d(130., 50., twice.instances.front()->get_offset().z()));
        pim_box(model, 170., 3);
        DynamicPrintConfig config = pim_config({ { "gcode_flavor", "klipper" }, { "retract_length_toolchange", "10,10,10,10" } });
        config.set_deserialize_strict(changes);
        const PimSliced sliced = pim_slice(print, model, config);
        const PimRun    run    = pim_run(sliced.gcode);
        CHECK(run.worst < 0.02);
        for (const auto &[tool, blob] : run.blob) {
            INFO("tool " << tool);
            CHECK(blob < 0.05);
        }
        CHECK(sliced.primed(8.) > 20);
        return sliced;
    };
    check("plain", {});
    check("exclude objects", { { "exclude_object", "1" } });
    check("draft shield", { { "draft_shield", "enabled" }, { "skirt_loops", "1" } });
    // The third tool has a wider nozzle: it stays out of the others' infill and they out of its.
    const PimSliced sizes = check("nozzle sizes", { { "nozzle_diameter", "0.4,0.4,0.6,0.6" } });
    for (const PimVisit &visit : sizes.visits)
        for (const PimVisit::Line &line : visit.lines)
            CHECK((line.x > 150.) == (visit.tool == 2));
}
