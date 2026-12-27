#include <catch2/catch.hpp>

// The pretend Bambu printer of a test copy (PretendPrinter.hpp): it exists in agent test mode only, every command the
// app gives it is refused and listed, and nothing about it is saved. No app here: a guard that lets a call through to
// the app's settings or to the network code ends the test with a crash, not with a pass.

// The wx / Windows headers first, as every GUI source has them (see bambu_ams_report_tests.cpp).
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/PretendPrinter.hpp"
#include "slic3r/GUI/Widgets/AxisCtrlButton.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
using nlohmann::json;

namespace {

MachineObject* add(DeviceManager& dev, const char* key)
{
    const PretendPrinter::Sample* s = PretendPrinter::find_sample(key);
    REQUIRE(s != nullptr);
    return dev.add_pretend_printer(s->dev_id, s->dev_name, s->dev_ip, s->printer_type);
}

int slots_loaded(const MachineObject& obj)
{
    int n = 0;
    for (const auto& unit : obj.amsList)
        for (const auto& slot : unit.second->trayList)
            n += slot.second->is_exists && !slot.second->type.empty() ? 1 : 0;
    return n;
}

// A call that must not reach the app: any use of it fails the test.
class NoAppContext : public ToolContext
{
public:
    json run_ui(const std::function<json()>&) override { throw std::logic_error("reached the app"); }
    json observe_ui(const std::function<json()>&) override { throw std::logic_error("reached the app"); }
    const std::string&    job_id() const override { return m_none; }
    bool                  cancelled() const override { return false; }
    ToolResult            call_child(const std::string&, const json&) override { throw std::logic_error("child call"); }
    std::set<std::string> lineage() const override { return {}; }
    void                  set_journal_args(json) override {}
    void                  begin_operation() override {}

private:
    std::string m_none;
};

const NativeCommand& tool(const std::string& name)
{
    const NativeCommand* found = Mcp::edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

// The code a tool refuses with, "" when it does not.
std::string refusal_code(const std::string& name, const json& args)
{
    NoAppContext ctx;
    try {
        tool(name).run(args, ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", "") : std::string();
    }
    return {};
}

} // namespace

TEST_CASE("Pretend printer: there is none outside agent test mode", "[PretendPrinter]")
{
    const AgentTestMode::ScopedForTests off(false);
    DeviceManager                       dev(nullptr);
    CHECK(add(dev, "x1c") == nullptr);
    CHECK(dev.localMachineList.empty());
    CHECK(dev.pretend_printer() == nullptr);
    CHECK_FALSE(dev.remove_pretend_printer());

    MachineObject obj(nullptr, "fake", "FAKEX100000001", "127.0.0.1");
    CHECK_FALSE(obj.make_pretend());
    CHECK_FALSE(obj.is_pretend());

    const json report{{"report", {{"print", {{"nozzle_temper", 30}}}}}};
    CHECK(refusal_code("pretend_printer_load", {{"sample", "x1c"}}) == "not_test_mode");
    CHECK(refusal_code("pretend_printer_report", report) == "not_test_mode");
    CHECK(refusal_code("pretend_printer_state", json::object()) == "not_test_mode");
    CHECK(refusal_code("pretend_printer_remove", json::object()) == "not_test_mode");
}

// The other half of this file's PR: the two arguments that go round what a person is asked.
TEST_CASE("A plate's own filament map and a slice without its question are refused outside agent test mode", "[PretendPrinter][Mcp]")
{
    const json map{{"plate", 0}, {"values", {{"filament_map", "2,1"}, {"filament_map_mode", "Manual"}}}};
    {
        const AgentTestMode::ScopedForTests off(false);
        CHECK(refusal_code("project_set_settings", map) == "not_test_mode");
        CHECK(refusal_code("plate_slice", {{"no_dialog", true}}) == "not_test_mode");
    }
    // In it both go on to the app, which this test does not have.
    const AgentTestMode::ScopedForTests on;
    NoAppContext                        ctx;
    CHECK_THROWS_AS(tool("project_set_settings").run(map, ctx), std::logic_error);
    CHECK_THROWS_AS(tool("plate_slice").run({{"no_dialog", true}}, ctx), std::logic_error);
}

TEST_CASE("Pretend printer: listed as a LAN printer, one at a time, and gone when removed", "[PretendPrinter]")
{
    const AgentTestMode::ScopedForTests on;
    DeviceManager                       dev(nullptr);
    MachineObject*                      x1c = add(dev, "x1c");
    REQUIRE(x1c != nullptr);
    CHECK(x1c->is_pretend());
    CHECK(x1c->is_lan_mode_printer());
    CHECK(x1c->is_connected());
    CHECK(x1c->has_access_right());
    CHECK(dev.pretend_printer() == x1c);
    CHECK(dev.get_my_machine_list().count("PRETEND-X1C-0001") == 1);
    dev.selected_machine = x1c->dev_id;

    MachineObject* h2d = add(dev, "h2d");
    REQUIRE(h2d != nullptr);
    CHECK(dev.pretend_printer() == h2d);
    CHECK(dev.localMachineList.size() == 1);
    CHECK(dev.selected_machine.empty());
    // The page may still point at the first one: it is kept.
    CHECK(x1c->dev_id == "PRETEND-X1C-0001");

    CHECK(dev.remove_pretend_printer());
    CHECK(dev.localMachineList.empty());
    CHECK(dev.pretend_printer() == nullptr);
    CHECK_FALSE(dev.remove_pretend_printer());

    // A real printer under that serial keeps its place.
    auto* real = new MachineObject(nullptr, "real", "PRETEND-X1C-0001", "127.0.0.1");
    dev.localMachineList.emplace(real->dev_id, real);
    CHECK(add(dev, "x1c") == nullptr);
    CHECK(dev.localMachineList.at("PRETEND-X1C-0001") == real);
}

TEST_CASE("Pretend printer: every command is refused, counted and named", "[PretendPrinter]")
{
    const AgentTestMode::ScopedForTests on;
    DeviceManager                       dev(nullptr);
    MachineObject*                      obj = add(dev, "x1c");
    REQUIRE(obj != nullptr);
    PretendPrinter::CommandLog& log = PretendPrinter::command_log();

    struct Case
    {
        const char*          kind;
        std::function<int()> send;
    };
    const json              action = json::object();
    const std::vector<Case> cases  = {
        {"pushing/pushall", [&] { return obj->command_request_push_all(true); }},
        {"info/get_version", [&] { return obj->command_get_version(); }},
        {"system/get_access_code", [&] { return obj->command_get_access_code(); }},
        {"print/ams_filament_setting", [&] { return obj->command_ams_filament_settings(0, 2, "GFA00", "GFSA00", "00AE42FF", "PLA", 190, 230); }},
        {"print/ams_change_filament", [&] { return obj->command_ams_change_filament(true, "0", "1"); }},
        {"print/ams_change_filament", [&] { return obj->command_ams_change_filament(false, "0", "1"); }},
        {"print/ams_user_setting", [&] { return obj->command_ams_user_settings(0, true, true); }},
        {"print/ams_control", [&] { return obj->command_ams_control("resume"); }},
        {"print/stop", [&] { return obj->command_task_abort(); }},
        {"print/pause", [&] { return obj->command_task_pause(); }},
        {"print/resume", [&] { return obj->command_task_resume(); }},
        {"print/gcode_line", [&] { return obj->command_set_nozzle(220); }},
        {"print/gcode_line", [&] { return obj->command_set_bed(60); }},
        {"print/gcode_line", [&] { return obj->command_control_fan_val(MachineObject::COOLING_FAN, 128); }},
        {"print/gcode_line", [&] { return obj->command_go_home(); }},
        {"print/print_speed", [&] { return obj->command_set_printing_speed(PrintingSpeedLevel::SPEED_LEVEL_SILENCE); }},
        {"system/ledctrl", [&] { return obj->command_set_chamber_light(MachineObject::LIGHT_EFFECT_ON); }},
        {"camera/ipcam_record_set", [&] { return obj->command_ipcam_record(true); }},
        {"xcam/xcam_control_set", [&] { return obj->command_xcam_control("first_layer_inspector", true); }},
        {"upgrade/upgrade_confirm", [&] { return obj->command_upgrade_confirm(); }},
        {"upgrade/start", [&] { return obj->command_upgrade_module("https://example.invalid/fw", "ota", "1"); }},
        {"print/project_file", [&] { return obj->publish_json(R"({"print":{"command":"project_file","url":"ftp://x/y.3mf","param":"secret"}})"); }},
        {"(unnamed command)", [&] { return obj->publish_json("not json"); }},
        // The two ways out below publish_json.
        {"print/direct", [&] { return obj->local_publish_json(R"({"print":{"command":"direct"}})"); }},
        {"print/direct", [&] { return obj->cloud_publish_json(R"({"print":{"command":"direct"}})"); }},
    };
    for (const Case& c : cases) {
        INFO(c.kind);
        log.clear();
        const unsigned long before = AgentTestMode::refused_count();
        CHECK(c.send() == -1);
        CHECK(log.total() == 1);
        REQUIRE(log.list().size() == 1);
        CHECK(log.list().front().kind == c.kind);
        CHECK(log.list().front().count == 1);
        CHECK(AgentTestMode::refused_count() == before + 1);
        // No address, link or code in what an agent reads.
        const std::string shown = log.list().front().detail.dump();
        CHECK(shown.find("://") == std::string::npos);
        CHECK(shown.find("secret") == std::string::npos);
    }

    log.clear();
    CHECK(obj->command_ams_filament_settings(0, 2, "GFA00", "GFSA00", "00AE42FF", "PLA", 190, 230) == -1);
    const json detail = log.list().front().detail;
    CHECK(detail.value("tray_color", "") == "00AE42FF");
    CHECK(detail.value("tray_info_idx", "") == "GFA00");
    CHECK(detail.value("nozzle_temp_max", 0) == 230);

    const unsigned long before = AgentTestMode::refused_count();
    CHECK(obj->connect() == -1);
    CHECK(AgentTestMode::refused_count() == before + 1);
}

TEST_CASE("Pretend printer: it stays refused if the mode is asked for no more", "[PretendPrinter]")
{
    DeviceManager  dev(nullptr);
    MachineObject* obj = nullptr;
    {
        const AgentTestMode::ScopedForTests on;
        obj = add(dev, "x1c");
    }
    REQUIRE(obj != nullptr);
    const AgentTestMode::ScopedForTests off(false);
    PretendPrinter::command_log().clear();
    CHECK(obj->command_task_pause() == -1);
    CHECK(PretendPrinter::command_log().total() == 1);
}

TEST_CASE("Pretend printer: its access code stays in memory and it is not saved as a LAN printer", "[PretendPrinter]")
{
    const AgentTestMode::ScopedForTests on;
    DeviceManager                       dev(nullptr);
    MachineObject*                      obj = add(dev, "x1c");
    REQUIRE(obj != nullptr);
    // Each of these writes to the app's settings for another printer, and there is no app here.
    obj->set_access_code("abc");
    CHECK(obj->get_access_code() == "abc");
    obj->set_user_access_code("def");
    CHECK(obj->get_user_access_code() == "def");
    CHECK(obj->get_access_code() == "def");
    DeviceManager::update_local_machine(*obj);
    obj->erase_user_access_code();
    CHECK(obj->get_user_access_code().empty());
    CHECK(obj->get_access_code() == "abc");
}

TEST_CASE("Pretend printer: the samples are obviously made up and are read as their printers", "[PretendPrinter]")
{
    CHECK(PretendPrinter::find_sample("p1s") == nullptr);
    struct Expected
    {
        const char* key;
        int         units, loaded;
        bool        two_extruders;
    };
    for (const Expected& e : {Expected{"x1c", 1, 3, false}, Expected{"a1", 1, 3, false}, Expected{"h2d", 3, 8, true},
                              Expected{"h3c", 1, 2, false}}) {
        INFO(e.key);
        const PretendPrinter::Sample* s = PretendPrinter::find_sample(e.key);
        REQUIRE(s != nullptr);
        CHECK(std::string(s->dev_id).rfind("PRETEND-", 0) == 0);
        CHECK(std::string(s->dev_name).rfind("Pretend ", 0) == 0);
        CHECK(std::string(s->dev_ip).rfind("192.0.2.", 0) == 0);

        const json report = PretendPrinter::sample_report(*s);
        CHECK(report["print"]["command"] == "push_status");
        CHECK(report["print"]["msg"] == 0);
        const std::string text = report.dump() + PretendPrinter::sample_version(*s).dump();
        for (const char* never : {"://", "192.168.", "10.0.", "rtsp", "access_code"}) {
            INFO(never);
            CHECK(text.find(never) == std::string::npos);
        }

        MachineObject obj(nullptr, s->dev_name, s->dev_id, s->dev_ip);
        obj.printer_type = s->printer_type;
        obj.parse_ams_report(report["print"], false);
        obj.parse_new_info(report["print"]);
        CHECK(int(obj.amsList.size()) == e.units);
        CHECK(slots_loaded(obj) == e.loaded);
        CHECK(obj.is_multi_extruders() == e.two_extruders);
    }
}

TEST_CASE("Pretend printer: a further report is checked and cleaned", "[PretendPrinter]")
{
    using PretendPrinter::check_report;
    CHECK_FALSE(check_report(json()).ok);
    CHECK_FALSE(check_report(json::object()).ok);
    CHECK_FALSE(check_report(json::parse(R"({"print": 1})")).ok);
    CHECK_FALSE(check_report(json::parse(R"({"system": {"command": "get_access_code"}})")).ok);
    CHECK_FALSE(check_report(json::parse(R"({"print": {}, "upgrade": {}})")).ok);
    CHECK_FALSE(check_report(json::parse(R"({"print": {"command": "gcode_line"}})")).ok);
    CHECK_FALSE(check_report(json{{"print", {{"big", std::string(PretendPrinter::MAX_REPORT_BYTES, 'x')}}}}).ok);
    CHECK_FALSE(check_report(json{{"print", {{"bad", "\xff"}}}}).ok);
    CHECK(check_report(json::parse(R"({"print": {"command": "push_status", "gcode_state": "RUNNING"}})")).ok);

    const auto c = check_report(json::parse(R"({"print": {
        "net": {"info": [{"ip": 1}]}, "ipcam": {"rtsp_url": "disable", "liveview": {"local": "x"}},
        "upload": {"file": "https://example.invalid/a"}, "links": ["a", "ftp://b"], "nozzle_temper": 30}})"));
    REQUIRE(c.ok);
    CHECK(c.report["print"].dump() == R"({"ipcam":{"liveview":{"local":"x"}},"links":["a"],"nozzle_temper":30,"upload":{}})");
    CHECK(c.dropped.size() == 4);
}

TEST_CASE("Pretend printer: a further report changes the one slot it names", "[PretendPrinter]")
{
    const PretendPrinter::Sample* s = PretendPrinter::find_sample("x1c");
    REQUIRE(s != nullptr);
    json report = PretendPrinter::sample_report(*s);
    PretendPrinter::merge_report(report, json::parse(R"({"print": {"nozzle_temper": 41, "ams": {"ams": [
        {"id": "0", "tray": [{"id": "2", "tray_type": "ABS", "tray_color": "0000FFFF"}]}]}}})"));
    const json& unit = report["print"]["ams"]["ams"][0];
    CHECK(report["print"]["nozzle_temper"] == 41);
    REQUIRE(unit["tray"].size() == 4);
    CHECK(unit["humidity"] == "4");
    CHECK(unit["tray"][2]["tray_type"] == "ABS");
    CHECK(unit["tray"][2]["tray_info_idx"] == "GFG99");
    CHECK(unit["tray"][0]["tray_type"] == "PLA");

    MachineObject obj(nullptr, s->dev_name, s->dev_id, s->dev_ip);
    obj.printer_type = s->printer_type;
    obj.parse_ams_report(report["print"], false);
    CHECK(obj.amsList.at("0")->trayList.at("2")->type == "ABS");

    // A second AMS is added; an id may be a number.
    PretendPrinter::merge_report(report, json::parse(R"({"print": {"ams": {"ams": [{"id": "1", "tray": []}]}}})"));
    CHECK(report["print"]["ams"]["ams"].size() == 2);
    json list = json::parse(R"([{"id": 1, "a": 1}])");
    PretendPrinter::merge_report(list, json::parse(R"([{"id": "1", "a": 2}])"));
    CHECK(list.size() == 1);
    CHECK(list[0]["a"] == 2);
}

TEST_CASE("Pretend printer: the list of commands counts by kind and is bounded", "[PretendPrinter]")
{
    PretendPrinter::CommandLog log;
    CHECK(log.note(R"({"print":{"command":"pause"}})", false) == "print/pause");
    CHECK(log.note(R"({"print":{"command":"resume"}})", true) == "print/resume");
    CHECK(log.note(R"({"print":{"command":"pause","ams_id":3}})", false) == "print/pause");
    const auto list = log.list();
    REQUIRE(list.size() == 2);
    CHECK(list[0].kind == "print/pause");
    CHECK(list[0].count == 2);
    CHECK(list[0].last == 3);
    CHECK(list[0].detail == json{{"ams_id", 3}});
    CHECK(list[1].secured);
    for (int i = 0; i < 200; ++i)
        log.note(json{{"print", {{"command", "kind_" + std::to_string(i)}}}}.dump(), false);
    CHECK(log.total() == 203);
    CHECK(log.list().size() == 64);
    CHECK(log.list().front().kind == "print/kind_199");
}

// Moves, fans and heating are all print/gcode_line: each press must be readable by itself.
TEST_CASE("Pretend printer: the latest commands are kept one by one, moves with their distance", "[PretendPrinter]")
{
    const AgentTestMode::ScopedForTests on;
    DeviceManager                       dev(nullptr);
    MachineObject*                      obj = add(dev, "x1c");
    REQUIRE(obj != nullptr);
    PretendPrinter::CommandLog& log = PretendPrinter::command_log();
    log.clear();
    CHECK(log.recent().empty());

    CHECK(obj->command_axis_control("X", 1.0, -10.0, 3000) == -1);
    CHECK(obj->command_axis_control("X", 1.0, 1.0, 3000) == -1);
    CHECK(obj->command_axis_control("E", 1.0, 10.0, 900) == -1);
    CHECK(obj->command_control_fan_val(MachineObject::COOLING_FAN, 127) == -1);
    CHECK(obj->command_go_home() == -1);
    CHECK(log.list().size() == 1);
    const std::vector<PretendPrinter::Noted> recent = log.recent();
    REQUIRE(recent.size() == 5);
    const char* const expected[] = {"G28", "M106 P1 S127", "G0 E10.0 F900", "G1 X1.0 F3000", "G1 X-10.0 F3000"};
    for (std::size_t i = 0; i < 5; ++i) {
        INFO(expected[i]);
        CHECK(recent[i].kind == "print/gcode_line");
        CHECK(recent[i].number == int(5 - i));
        CHECK(recent[i].detail.value("param", std::string()).find(expected[i]) != std::string::npos);
    }

    CHECK(obj->command_set_printing_speed(PrintingSpeedLevel::SPEED_LEVEL_RAPID) == -1);
    CHECK(log.recent().front().kind == "print/print_speed");
    CHECK(log.recent().front().detail.value("param", std::string()) == "3");
    CHECK(obj->command_set_chamber(45) == -1);
    CHECK(log.recent().front().detail.value("ctt_val", 0) == 45);

    for (int i = 0; i < 50; ++i)
        log.note(R"({"print":{"command":"pause"}})", false);
    CHECK(log.recent().size() == 20);
    CHECK(log.recent().front().number == 57);
    log.clear();
    CHECK(log.recent().empty());
}

TEST_CASE("The Device tab's controls are worked in agent test mode and on the pretend printer only", "[PretendPrinter][Mcp]")
{
    using PretendPrinter::control_refusal;
    const int   pretend = 0, real = 0;
    const void* none = nullptr;
    // Outside test mode, whatever is selected.
    CHECK(control_refusal(false, &pretend, &pretend, &pretend).code == "not_test_mode");
    CHECK(control_refusal(false, none, &real, &real).code == "not_test_mode");
    CHECK(control_refusal(false, none, none, none).code == "not_test_mode");
    // In it: no printer, a real one, and a pretend one that is loaded but not selected or not on the page yet.
    CHECK(control_refusal(true, none, none, none).code == "not_pretend_printer");
    CHECK(control_refusal(true, none, &real, &real).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, &real, &real).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, &real, &pretend).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, none, &pretend).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, &pretend, &real).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, &pretend, none).code == "not_pretend_printer");
    CHECK(control_refusal(true, &pretend, &pretend, &pretend).code.empty());
    CHECK_FALSE(control_refusal(true, none, none, none).why.empty());
}

TEST_CASE("The move dial: a press on each part's own point is that part", "[PretendPrinter][AxisDial]")
{
    // The dial's own sizes at 100 % and at 175 %.
    for (const double scale : {1.0, 1.75}) {
        const AxisDial::Rings rings{105 * scale, 58 * scale, 24 * scale, 23 * scale, 4 * scale};
        for (int part = 0; part < AxisDial::PARTS; ++part) {
            INFO(part);
            const wxPoint at = AxisDial::part_centre(rings, part);
            CHECK(AxisDial::part_at(rings, at.x, at.y) == part);
            CHECK_FALSE(std::string(AxisDial::part_name(part)).empty());
        }
        CHECK(AxisDial::part_at(rings, 0, -106 * scale) == AxisDial::NONE);
        CHECK(AxisDial::part_at(rings, 50 * scale, 50 * scale) == AxisDial::NONE); // a gap
        CHECK(AxisDial::part_at(rings, 23.5 * scale, 0) == AxisDial::KEEP);
    }
    CHECK(std::string(AxisDial::part_name(0)) == "Y +10");
    CHECK(std::string(AxisDial::part_name(5)) == "X -1");
    CHECK(std::string(AxisDial::part_name(AxisDial::NONE)).empty());
}

TEST_CASE("Pretend printer: its commands are registered as three changes and a read", "[PretendPrinter][Mcp]")
{
    for (const char* name : {"pretend_printer_load", "pretend_printer_report", "pretend_printer_remove"}) {
        INFO(name);
        // A report arrives under an open dialog, as a printer's does.
        CHECK(tool(name).guard == (std::string(name) == "pretend_printer_report" ? GuardClass::Recover : GuardClass::Mutate));
        CHECK_FALSE(tool(name).read_only);
    }
    CHECK(tool("pretend_printer_state").guard == GuardClass::Inspect);
    CHECK(tool("pretend_printer_state").read_only);

    const auto check = [](const char* name, const char* args) { return Mcp::validate_arguments(tool(name).input_schema, json::parse(args)); };
    for (const PretendPrinter::Sample& s : PretendPrinter::samples()) {
        INFO(s.key);
        CHECK(Mcp::validate_arguments(tool("pretend_printer_load").input_schema, json{{"sample", s.key}}).empty());
    }
    CHECK_FALSE(check("pretend_printer_load", "{}").empty());
    CHECK_FALSE(check("pretend_printer_load", R"({"sample": "p1s"})").empty());
    CHECK_FALSE(check("pretend_printer_load", R"({"sample": "x1c", "ip": "127.0.0.1"})").empty());
    CHECK(check("pretend_printer_report", R"({"report": {"print": {}}})").empty());
    CHECK_FALSE(check("pretend_printer_report", R"({"report": "text"})").empty());

    const AgentTestMode::ScopedForTests on;
    CHECK(refusal_code("pretend_printer_report", {{"report", {{"info", json::object()}}}}) == "invalid_argument");
}
