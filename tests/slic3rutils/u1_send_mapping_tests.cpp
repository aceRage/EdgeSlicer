#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <clocale>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/GUI/RemoteSend.hpp"
#include "slic3r/GUI/SnapmakerLan.hpp"
#include "slic3r/Utils/WorkListPage.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;
using json = nlohmann::json;

namespace {

SnapmakerLan::FileFilament filament(int index, const std::string& color)
{
    SnapmakerLan::FileFilament f;
    f.index = index;
    f.color = color;
    f.type  = "PLA";
    return f;
}

SnapmakerLan::Toolhead head(int index, const std::string& color, bool loaded = true)
{
    SnapmakerLan::Toolhead t;
    t.index  = index;
    t.type   = "PLA";
    t.color  = color;
    t.loaded = loaded;
    return t;
}

const char* RED   = "#D93A2B";
const char* WHITE = "#F5F5F5";

} // namespace

// Two filaments put on each other's tool (filament_nozzle_assignment = 2,1): the G-code's T0 is filament 2
// and its T1 filament 1 (GCodeProcessorResult::output_tool_filaments = { 1, 0 }).
TEST_CASE("U1 send: the extruder map names the G-code's tools when filaments moved to other tools", "[SnapmakerLan][U1Mapping]")
{
    const std::vector<int> tool_filaments = { 1, 0, 2, 3 };
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 0) == 1);
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 1) == 0);
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 2) == -1); // its own number
    CHECK(GcodeArchive::gcode_tool_of({}, 1) == -1);             // nothing moved

    std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE) };
    for (auto& f : fils) f.tool = GcodeArchive::gcode_tool_of(tool_filaments, f.index);
    // Red is loaded on toolhead 1, white on toolhead 3.
    const std::vector<SnapmakerLan::Toolhead> heads = { head(0, RED), head(1, "#0000FF"), head(2, WHITE), head(3, "", false) };
    const std::vector<int>                    byfil = SnapmakerLan::auto_match(fils, heads);
    CHECK(byfil == std::vector<int>{ 0, 2 }); // the phone's mapping stays by project filament
    const std::vector<int> bytool = SnapmakerLan::gcode_mapping(fils, byfil);
    CHECK(bytool == std::vector<int>{ 2, 0 }); // T0 is the white filament, T1 the red one
    CHECK(SnapmakerLan::mapping_script(bytool).find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=2\n"
                                                    "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=0\n") == 0);
}

TEST_CASE("U1 send: a filament moved to a tool past the filament count", "[SnapmakerLan][U1Mapping]")
{
    std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE) };
    fils[0].tool = 3;
    CHECK(SnapmakerLan::gcode_mapping(fils, { 2, 1 }) == std::vector<int>{ -1, 1, -1, 2 });
}

TEST_CASE("U1 send: without moved filaments the mapping is unchanged", "[SnapmakerLan][U1Mapping]")
{
    const std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE), filament(2, RED) };
    CHECK(SnapmakerLan::gcode_mapping(fils, { 1, -1, 0 }) == std::vector<int>{ 1, -1, 0 });
    CHECK(SnapmakerLan::gcode_mapping(fils, {}).empty());
}

TEST_CASE("U1 reprint: the archive keeps the tool a filament moved to, and only then", "[SnapmakerLan][U1Mapping]")
{
    GcodeArchive::Meta m;
    m.filaments = { { 0, "PLA", RED, 5.0, 1 }, { 1, "PLA", WHITE, 6.0, 0 }, { 2, "PLA", RED, 1.0 } };
    const json side = GcodeArchive::sidecar_json(m);
    CHECK(side["filaments"][0]["tool"] == 1);
    CHECK(side["filaments"][1]["tool"] == 0);
    CHECK_FALSE(side["filaments"][2].contains("tool"));

    const std::vector<SnapmakerLan::FileFilament> fils = RemoteSend::file_filaments_of_record(side);
    REQUIRE(fils.size() == 3);
    CHECK(SnapmakerLan::gcode_mapping(fils, { 0, 2, 3 }) == std::vector<int>{ 2, 0, 3 });
}

// ---- the nozzle a filament was sliced for ----

namespace {

SnapmakerLan::FileFilament sliced(int index, const std::string& color, double nozzle, const std::string& flow = "standard")
{
    SnapmakerLan::FileFilament f = filament(index, color);
    f.nozzle = nozzle;
    f.flow   = flow;
    return f;
}

SnapmakerLan::Toolhead fitted(int index, const std::string& color, double nozzle, const std::string& flow = "standard", bool loaded = true)
{
    SnapmakerLan::Toolhead t = head(index, color, loaded);
    t.nozzle = nozzle;
    t.flow   = flow;
    return t;
}

} // namespace

TEST_CASE("U1 send: the automatic match takes the nearest colour among the toolheads whose nozzle fits", "[SnapmakerLan][U1Nozzle]")
{
    // Red was sliced for 0.6; the red spool is on a 0.4 toolhead, the 0.6 ones hold blue and orange.
    const std::vector<SnapmakerLan::Toolhead> heads = { fitted(0, RED, 0.4), fitted(1, WHITE, 0.4), fitted(2, "#0000FF", 0.6),
                                                        fitted(3, "#E07030", 0.6) };
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.6), sliced(1, WHITE, 0.4) }, heads) == std::vector<int>{ 3, 1 });
    // Sliced for 0.4 it goes to the red spool, as ever.
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.4), sliced(1, WHITE, 0.4) }, heads) == std::vector<int>{ 0, 1 });
    // Material never decides, with or without a nozzle to look at.
    std::vector<SnapmakerLan::Toolhead> petg = heads;
    petg[3].type = "PETG";
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.6) }, petg) == std::vector<int>{ 3 });
}

TEST_CASE("U1 send: filaments sliced for one nozzle share its toolhead rather than take a wrong one", "[SnapmakerLan][U1Nozzle]")
{
    const std::vector<SnapmakerLan::Toolhead> heads = { fitted(0, RED, 0.4), fitted(1, WHITE, 0.6), fitted(2, "#0000FF", 0.4) };
    CHECK(SnapmakerLan::auto_match({ sliced(0, WHITE, 0.6), sliced(1, RED, 0.6) }, heads) == std::vector<int>{ 1, 1 });
    // Same colour, another nozzle: no sharing.
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.4), sliced(1, RED, 0.6) }, heads) == std::vector<int>{ 0, 1 });
}

TEST_CASE("U1 send: when no fitting toolhead is loaded the match is one the send refuses with the reason", "[SnapmakerLan][U1Nozzle]")
{
    // The 0.6 toolhead is empty: that one, so the person is told to load it.
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.6) }, { fitted(0, RED, 0.4), fitted(1, "", 0.6, "standard", false) }) == std::vector<int>{ 1 });
    // No 0.6 toolhead at all: the first loaded one, refused by its nozzle.
    const std::vector<SnapmakerLan::Toolhead> small = { fitted(0, "", 0.4, "standard", false), fitted(1, RED, 0.4) };
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.6) }, small) == std::vector<int>{ 1 });
    CHECK_FALSE(SnapmakerLan::nozzle_misfit(sliced(0, RED, 0.6), small[1]).empty());
}

TEST_CASE("U1 send: a Standard slice leaves the only High Flow nozzle to the filament that needs it", "[SnapmakerLan][U1Nozzle]")
{
    const std::vector<SnapmakerLan::Toolhead> heads = { fitted(0, WHITE, 0.4), fitted(1, RED, 0.4, "high_flow") };
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.4), sliced(1, "#C03020", 0.4, "high_flow") }, heads) == std::vector<int>{ 0, 1 });
    // Alone, a Standard slice may use it.
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.4) }, heads) == std::vector<int>{ 1 });
}

TEST_CASE("U1 send: unknown nozzles match and fit as before", "[SnapmakerLan][U1Nozzle]")
{
    const std::vector<SnapmakerLan::Toolhead> bare = { head(0, WHITE), head(1, RED), head(2, "", false) };
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.6, "high_flow"), sliced(1, WHITE, 0.4) }, bare) == std::vector<int>{ 1, 0 });
    CHECK(SnapmakerLan::auto_match({ filament(0, RED) }, { fitted(0, WHITE, 0.4), fitted(1, RED, 0.6) }) == std::vector<int>{ 1 });
    CHECK(SnapmakerLan::auto_match({ filament(0, RED), filament(1, WHITE), filament(2, "#00FF00") }, bare) == std::vector<int>{ 1, 0, 0 });
    CHECK(SnapmakerLan::auto_match({ sliced(0, RED, 0.4) }, {}) == std::vector<int>{ 0 });
    CHECK(SnapmakerLan::nozzle_misfit(sliced(0, RED, 0.6, "high_flow"), bare[1]).empty());
    CHECK(SnapmakerLan::nozzle_misfit(filament(0, RED), fitted(0, RED, 0.4)).empty());
}

TEST_CASE("U1 send: the refusal names the filament, the toolhead and both nozzles", "[SnapmakerLan][U1Nozzle]")
{
    using SnapmakerLan::nozzle_misfit;
    CHECK(nozzle_misfit(sliced(1, RED, 0.6), fitted(0, RED, 0.4)) ==
          "filament 2 was sliced for a 0.6 mm nozzle, but toolhead 1 has a 0.4 mm one (as set on the printer); "
          "pick a toolhead with a 0.6 mm nozzle or slice for this one");
    SnapmakerLan::Toolhead guessed = fitted(2, RED, 0.4, "");
    guessed.nozzle_from_preset     = true;
    CHECK(nozzle_misfit(sliced(0, RED, 0.2), guessed).find("toolhead 3 has a 0.4 mm one (by the printer preset; the printer does not report it)") !=
          std::string::npos);
    CHECK(nozzle_misfit(sliced(0, RED, 0.4, "high_flow"), fitted(3, RED, 0.4)).find("sliced for a High Flow nozzle, but toolhead 4 has a Standard one") !=
          std::string::npos);
    CHECK(nozzle_misfit(sliced(0, RED, 0.4), fitted(3, RED, 0.4, "high_flow")).empty());
    CHECK(nozzle_misfit(sliced(0, RED, 0.4), fitted(3, RED, 0.4)).empty());
}

TEST_CASE("U1 probe: each toolhead's nozzle size and type come from its extruder object", "[SnapmakerLan][U1Nozzle]")
{
    const std::vector<SnapmakerLan::Toolhead> heads = SnapmakerLan::toolheads_of(json::parse(R"({
        "print_task_config": {"filament_type": ["PLA", "PLA", "PLA"], "filament_color_rgba": ["D93A2BFF", "F5F5F5FF", "000000FF"],
                              "filament_exist": [true, true, false]},
        "extruder":  {"temperature": 25.0, "nozzle_diameter": 0.4, "nozzle_volume_type": "standard"},
        "extruder1": {"temperature": 25.0, "nozzle_diameter": 0.6, "nozzle_volume_type": "high_flow"},
        "extruder2": {"temperature": 25.0}})"));
    REQUIRE(heads.size() == 3);
    CHECK(heads[0].nozzle == Approx(0.4));
    CHECK(heads[0].flow == "standard");
    CHECK(heads[1].nozzle == Approx(0.6));
    CHECK(heads[1].flow == "high_flow");
    CHECK(heads[2].nozzle == 0.); // a firmware that does not report it
    CHECK(heads[2].flow.empty());
}

TEST_CASE("U1 send: the sliced file says which nozzle each filament needs", "[SnapmakerLan][U1Nozzle]")
{
    // The comment lines of a real U1 file (0.4 / 0.6 / 0.4 / 0.4), the two filaments on each other's tool.
    const WorkListPage::FileMeta swapped = WorkListPage::read_gcode_meta("; filament_volume_type = high_flow,standard\n"
                                                                         "; filament_colour = #F5F5F5;#D93A2B\n"
                                                                         "; filament_type = PLA;PLA\n"
                                                                         "; filament_volume_type = standard\n"
                                                                         "; nozzle_diameter = 0.4,0.6,0.4,0.4\n");
    std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE) };
    fils[0].tool = 1;
    fils[1].tool = 0;
    std::vector<SnapmakerLan::Toolhead> heads = { fitted(0, RED, 0.6), head(1, WHITE), head(2, ""), head(3, "") };
    SnapmakerLan::apply_sliced_nozzles(fils, heads, swapped);
    CHECK(fils[0].nozzle == Approx(0.6));
    CHECK(fils[0].flow == "standard");
    CHECK(fils[1].nozzle == Approx(0.4));
    CHECK(fils[1].flow == "high_flow");
    // What the printer reports stays; what it does not is the file's printer preset's.
    CHECK(heads[0].nozzle == Approx(0.6));
    CHECK_FALSE(heads[0].nozzle_from_preset);
    CHECK(heads[1].nozzle == Approx(0.6));
    CHECK(heads[1].nozzle_from_preset);
    CHECK(heads[2].nozzle == Approx(0.4));

    // Two filaments on one tool: the G-code keeps their numbers and the file keeps the assignment.
    const WorkListPage::FileMeta shared = WorkListPage::read_gcode_meta("; filament_type = PLA;PLA\n; filament_nozzle_assignment = 2,2\n"
                                                                        "; nozzle_diameter = 0.4,0.6,0.4,0.4\n");
    CHECK(WorkListPage::sliced_nozzle(shared, 0) == Approx(0.6));
    CHECK(WorkListPage::sliced_nozzle(shared, 1) == Approx(0.6));
    CHECK(WorkListPage::sliced_nozzle(shared, 2) == Approx(0.4));
    CHECK(WorkListPage::sliced_nozzle(WorkListPage::FileMeta(), 0) == 0.);

    // A file that says nothing leaves both sides unknown.
    std::vector<SnapmakerLan::FileFilament> plain = { filament(0, RED) };
    std::vector<SnapmakerLan::Toolhead>     bare  = { head(0, RED) };
    SnapmakerLan::apply_sliced_nozzles(plain, bare, WorkListPage::FileMeta());
    CHECK(plain[0].nozzle == 0.);
    CHECK(plain[0].flow.empty());
    CHECK(bare[0].nozzle == 0.);
}

TEST_CASE("U1 reprint: the tools of an older record come from the archived G-code", "[SnapmakerLan][U1Mapping]")
{
    using SnapmakerLan::restore_gcode_tools;
    auto meta = [](std::vector<std::string> colours, std::vector<std::string> types) {
        WorkListPage::FileMeta m;
        m.filament_colours = std::move(colours);
        m.filament_types   = std::move(types);
        return m;
    };
    auto tools = [](const std::vector<SnapmakerLan::FileFilament>& fils) {
        std::vector<int> out;
        for (const auto& f : fils) out.push_back(f.tool);
        return out;
    };
    const std::vector<SnapmakerLan::FileFilament> two = { filament(0, RED), filament(1, WHITE) };

    auto f = two;
    restore_gcode_tools(f, meta({ WHITE, RED }, { "PLA", "PLA" }), { 0, 1 });
    CHECK(tools(f) == std::vector<int>{ 1, 0 });
    f = two; // red on T3, white on T1; the tools nobody prints with carry filament 1's values
    restore_gcode_tools(f, meta({ RED, WHITE, RED, RED }, { "PLA", "PLA", "PLA", "PLA" }), { 1, 3 });
    CHECK(tools(f) == std::vector<int>{ 3, -1 });
    f = two; // both moved
    restore_gcode_tools(f, meta({ RED, RED, RED, "#f5f5f5" }, { "PLA", "PLA", "PLA", "PLA" }), { 2, 3 });
    CHECK(tools(f) == std::vector<int>{ 2, 3 });

    // Nothing moved, two alike, or a file that does not match the record: as before.
    f = two;
    restore_gcode_tools(f, meta({ RED, WHITE }, { "PLA", "PLA" }), { 0, 1 });
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = { filament(0, RED), filament(1, RED) };
    restore_gcode_tools(f, meta({ RED, RED }, { "PLA", "PLA" }), { 0, 1 });
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = two;
    restore_gcode_tools(f, meta({ "#00FF00", RED }, { "PLA", "PLA" }), { 0, 1 });
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = two;
    restore_gcode_tools(f, meta({ WHITE, RED }, { "PETG", "PLA" }), { 0, 1 });
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = two;
    restore_gcode_tools(f, meta({ WHITE, RED, RED }, { "PLA", "PLA", "PLA" }), { 0, 1, 2 });
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = two;
    restore_gcode_tools(f, WorkListPage::FileMeta(), {});
    CHECK(tools(f) == std::vector<int>{ -1, -1 });
    f = { filament(0, RED), filament(1, WHITE), filament(2, "#0000FF") };
    f[1].used = false; // unused filaments take no part
    restore_gcode_tools(f, meta({ "#0000FF", WHITE, RED }, { "PLA", "PLA", "PLA" }), { 0, 2 });
    CHECK(tools(f) == std::vector<int>{ 2, -1, 0 });
}

TEST_CASE("U1 reprint: the tools a G-code file prints with", "[SnapmakerLan][U1Mapping]")
{
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("u1tools-%%%%%%%%");
    boost::filesystem::create_directories(dir);
    const std::string path = (dir / "a.gcode").string();
    {
        boost::nowide::ofstream out(path, std::ios::binary);
        out << "; T5 in a comment\nM104 S0 T1 A0\nT3\nG1 X1 E1\r\nT0\r\nTIMELAPSE\nT3\n";
    }
    CHECK(WorkListPage::used_tools(path) == std::set<int>{ 0, 3 });
    CHECK(WorkListPage::used_tools((dir / "none.gcode").string()).empty());
    boost::filesystem::remove_all(dir);
}

TEST_CASE("U1 send: a comma-decimal UI language still reads the file's nozzle sizes", "[SnapmakerLan][U1Nozzle]")
{
    const std::string previous = std::setlocale(LC_NUMERIC, nullptr);
    for (const char* name : { "de_DE.UTF-8", "de-DE", "German" })
        if (std::setlocale(LC_NUMERIC, name) != nullptr) break;
    const std::vector<double> nozzles = WorkListPage::read_gcode_meta("; nozzle_diameter = 0.4,0.6\n").nozzles;
    std::setlocale(LC_NUMERIC, previous.c_str());
    CHECK(nozzles == std::vector<double>{ 0.4, 0.6 });
}

// Work List PR 11: the Prepare tab's choice may name one filament of several.
TEST_CASE("U1 send: a mapping that leaves filaments out is completed", "[u1_send]")
{
    auto fil = [](int index, const std::string& colour, double nozzle) {
        SnapmakerLan::FileFilament f;
        f.index  = index;
        f.color  = colour;
        f.type   = "PLA";
        f.nozzle = nozzle;
        return f;
    };
    auto head = [](int index, const std::string& colour, double nozzle, bool loaded = true) {
        SnapmakerLan::Toolhead t;
        t.index  = index;
        t.color  = colour;
        t.type   = "PLA";
        t.nozzle = nozzle;
        t.loaded = loaded;
        return t;
    };
    const std::vector<SnapmakerLan::FileFilament> fils  = { fil(0, "#FF0000", 0.4), fil(1, "#FF0000", 0.4), fil(2, "#0000FF", 0.6) };
    const std::vector<SnapmakerLan::Toolhead>     heads = { head(0, "#FF0000", 0.4), head(1, "#FF1010", 0.4), head(2, "#0000FF", 0.4), head(3, "#00FF00", 0.6) };

    std::vector<int> m = { 0, -1, -1 }; // filament 1 chosen; its colour's toolhead is taken, blue fits only T4
    SnapmakerLan::complete_mapping(fils, heads, m);
    CHECK(m == std::vector<int>{ 0, 1, 3 });

    m = { 3, 1, 0 }; // everything chosen: left alone, right or wrong (the nozzle check speaks)
    SnapmakerLan::complete_mapping(fils, heads, m);
    CHECK(m == std::vector<int>{ 3, 1, 0 });

    // No spare toolhead fits: the same as an automatic mapping gives it, shared if need be.
    const std::vector<SnapmakerLan::Toolhead> two = { head(0, "#FF0000", 0.4), head(1, "#FFFFFF", 0.4, false) };
    m = { 0, -1 };
    SnapmakerLan::complete_mapping({ fils[0], fils[1] }, two, m);
    CHECK(m == std::vector<int>{ 0, 0 });
}
