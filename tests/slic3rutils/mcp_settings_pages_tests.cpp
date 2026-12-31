// Edge (mcp gaps 19): the undo icons of the settings pages as widget_list names them, scrolling to one, the plate type
// among the project's settings, plate_add / plate_delete, a filament slot's colour, and the rows of an open drop-down list. Nothing here runs the app: what an arrow does and which
// rows a page shows is checked in a test copy (tools/mcp/edge_mcp.py).

#include <catch2/catch.hpp>

#include "plain_wx_app.hpp"

#include "slic3r/GUI/AgentRegions.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpReach.hpp"
#include "slic3r/GUI/Mcp/McpSettingRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/OG_CustomCtrl.hpp"
#include "slic3r/GUI/Widgets/DropDown.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <wx/bitmap.h>
#include <wx/frame.h>
#include <wx/panel.h>
#include <wx/scrolwin.h>

#include <nlohmann/json.hpp>

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

const NativeCommand& tool(const std::string& name)
{
    const NativeCommand* found = edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

std::string check(const char* name, const json& args) { return validate_arguments(tool(name).input_schema, args); }

// Counts the closures that would have reached the app and runs none.
struct NoUi : ToolContext
{
    int         ui_calls = 0;
    std::string id;
    json        run_ui(const std::function<json()>&) override
    {
        ++ui_calls;
        throw ToolFailure("no ui", {{"code", "no_ui"}});
    }
    json                  observe_ui(const std::function<json()>& fn) override { return run_ui(fn); }
    const std::string&    job_id() const override { return id; }
    bool                  cancelled() const override { return false; }
    ToolResult            call_child(const std::string&, const json&) override { return ToolResult::error("no child"); }
    std::set<std::string> lineage() const override { return {}; }
    void                  set_journal_args(json) override {}
    void                  begin_operation() override {}
};

// The code a command refuses with; "no_ui" when it went on to the app.
std::string code_of(const std::string& name, const json& args)
{
    NoUi ctx;
    try {
        tool(name).run(args, ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", std::string()) : std::string();
    }
    return "ran";
}

const std::vector<int> kPlateTypes{Slic3r::btPC, Slic3r::btPEI, Slic3r::btPTE};

} // namespace

TEST_CASE("an undo icon says its state only where the page draws one", "[Mcp][McpSettingsPages]")
{
    CHECK(revert_icon_state("undo") == "changed");
    CHECK(revert_icon_state("lock_normal") == "own value");
    // Empty pictures: a person sees nothing there.
    CHECK(revert_icon_state("dot").empty());
    CHECK(revert_icon_state("unlock_normal").empty());
    CHECK(revert_icon_state("").empty());
}

TEST_CASE("an undo icon carries its setting's key, and a refused setting stays refused", "[Mcp][McpSettingsPages]")
{
    CHECK(agent_option_key("wall_loops") == "wall_loops");
    CHECK(agent_option_key("nozzle_diameter#1") == "nozzle_diameter[1]");
    CHECK(refused_write_class_of_field(agent_option_key("post_process#0")) == "program");
    CHECK(refused_write_class_of_field(agent_option_key("print_host")) == "connection");
    CHECK(refused_write_class_of_field(agent_option_key("filament_z_hop#0")).empty());
}

TEST_CASE("two rows with one label are told apart by their setting", "[Mcp][McpSettingsPages]")
{
    AgentRegion a;
    a.kind   = "revert";
    a.label  = "Extra length on restart";
    a.option = "retract_restart_extra[0]";
    AgentRegion b = a;
    b.option      = "retract_restart_extra_toolchange[0]";
    CHECK(region_name(a) != region_name(b));
    // A part without a setting keeps the name it had.
    AgentRegion tile;
    tile.kind  = "project_tile";
    tile.label = "Cube";
    CHECK(region_name(tile) == "project_tile:Cube");
}

TEST_CASE("a part of a tall panel is scrolled into view, not the panel's top", "[Mcp][McpSettingsPages]")
{
    PlainWxApp wx_app;
    auto*      frame  = new wxFrame(nullptr, wxID_ANY, "rows", wxDefaultPosition, wxSize(400, 300));
    auto*      scroll = new wxScrolledWindow(frame, wxID_ANY, wxPoint(0, 0), wxSize(300, 200));
    auto*      rows   = new wxPanel(scroll, wxID_ANY, wxPoint(0, 0), wxSize(250, 2000));
    scroll->SetScrollRate(10, 10);
    scroll->SetVirtualSize(250, 2000);
    const wxRect part(20, 1000, 16, 16);
    auto         inside = [&] {
        const wxPoint at = rows->ClientToScreen(part.GetPosition()) - scroll->ClientToScreen(wxPoint(0, 0));
        return at.y >= 0 && at.y + part.height <= scroll->GetClientSize().y;
    };
    REQUIRE_FALSE(inside());
    CHECK(scroll_into_view(rows, part));
    CHECK(inside());
    CHECK_FALSE(scroll_into_view(rows, part)); // it is there: nothing moves
    frame->Destroy();
}

TEST_CASE("the plate type is chosen among the types the printer offers", "[Mcp][McpSettingsPages]")
{
    const BedTypeRequest named = resolve_bed_type("Textured PEI Plate", false, kPlateTypes);
    CHECK(named.code.empty());
    CHECK(named.type == Slic3r::btPTE);
    CHECK(resolve_bed_type("textured_pei-plate", true, kPlateTypes).type == Slic3r::btPTE);
    // Not offered there, and no plate at all.
    CHECK(resolve_bed_type("Engineering Plate", false, kPlateTypes).code == "invalid_value");
    CHECK(resolve_bed_type("Glass", true, kPlateTypes).code == "invalid_value");
    CHECK(resolve_bed_type("", true, kPlateTypes).code == "invalid_value");
    // As the project: for a plate only.
    for (const std::optional<std::string>& follow : {std::optional<std::string>(), std::optional<std::string>("Default Plate")}) {
        const BedTypeRequest plate = resolve_bed_type(follow, true, kPlateTypes);
        CHECK(plate.code.empty());
        CHECK(plate.type == Slic3r::btDefault);
        CHECK(resolve_bed_type(follow, false, kPlateTypes).code == "invalid_value");
    }
    // A printer with one type.
    CHECK(resolve_bed_type("Textured PEI Plate", false, {}).code == "one_bed_type");
    CHECK(resolve_bed_type(std::nullopt, true, {}).code == "one_bed_type");
    // Every type the app knows has a name that reads back.
    for (int type = int(Slic3r::btDefault) + 1; type < int(Slic3r::btCount); ++type) {
        INFO(type);
        CHECK_FALSE(bed_type_key_name(type).empty());
        CHECK(resolve_bed_type(bed_type_key_name(type), true, {type}).type == type);
    }
    CHECK(bed_type_key_name(99).empty());
}

TEST_CASE("curr_bed_type is a project setting with rules of its own", "[Mcp][McpSettingsPages]")
{
    CHECK(is_project_setting_key("curr_bed_type"));
    CHECK_FALSE(is_project_config_key("curr_bed_type")); // never written straight into the project config
    CHECK(check("project_set_settings", {{"values", {{"curr_bed_type", "Cool Plate"}}}}).empty());
    CHECK(check("project_set_settings", {{"plate", 1}, {"values", {{"curr_bed_type", nullptr}}}}).empty());

    // Outside agent test mode, where the look for an open .gcode file does not come first.
    const Slic3r::AgentTestMode::ScopedForTests off(false);
    CHECK(code_of("settings_set", {{"values", {{"curr_bed_type", "Cool Plate"}}}}) == "project_key");
    CHECK(code_of("project_set_settings", {{"values", {{"curr_bed_type", 3}}}}) == "invalid_value");
    CHECK(code_of("project_set_settings", {{"values", {{"curr_bed_type", "Cool Plate"}, {"flush_multiplier", 1}}}}) == "invalid_argument");
    CHECK(code_of("project_set_settings", {{"values", {{"curr_bed_type", "Cool Plate"}}}}) == "no_ui");
}

TEST_CASE("a plate's own type, plate_add and plate_delete work in agent test mode only", "[Mcp][McpSettingsPages]")
{
    CHECK(check("plate_add", json::object()).empty());
    CHECK_FALSE(check("plate_add", {{"count", 2}}).empty());
    CHECK(check("plate_delete", {{"plate", 1}}).empty());
    CHECK_FALSE(check("plate_delete", json::object()).empty());
    CHECK_FALSE(check("plate_delete", {{"plate", -1}}).empty());

    const json own{{"plate", 0}, {"values", {{"curr_bed_type", "Cool Plate"}}}};
    {
        const Slic3r::AgentTestMode::ScopedForTests off(false);
        CHECK(code_of("plate_add", json::object()) == "not_test_mode");
        CHECK(code_of("plate_delete", {{"plate", 0}}) == "not_test_mode");
        CHECK(code_of("project_set_settings", own) == "not_test_mode");
    }
    const Slic3r::AgentTestMode::ScopedForTests on(true);
    CHECK(gcode_viewer_rule("plate_add") == GcodeViewerRule::Refused);
    CHECK(gcode_viewer_rule("plate_delete") == GcodeViewerRule::Refused);
    CHECK(code_of("plate_add", json::object()) == "no_ui");
    CHECK(code_of("plate_delete", {{"plate", 0}}) == "no_ui");
    CHECK(code_of("project_set_settings", own) == "no_ui");
}

TEST_CASE("a filament slot's colours are checked before they are set", "[Mcp][McpSettingsPages]")
{
    const FilamentColourRequest one = parse_filament_colour({{"slot", 1}, {"colours", "#ff8000"}});
    CHECK(one.why.empty());
    CHECK(one.slot == 1);
    CHECK(one.colours == std::vector<std::string>{"#FF8000"});
    CHECK_FALSE(one.gradient);

    const auto colours = [](std::size_t count, bool gradient) {
        return parse_filament_colour({{"slot", 0}, {"colours", std::vector<std::string>(count, "#102030")}, {"gradient", gradient}}).why.empty();
    };
    // Side by side 1 to 4, one after another 2 to 5: what the colour dialog lets a person pick.
    CHECK_FALSE(colours(0, false));
    CHECK(colours(1, false));
    CHECK(colours(4, false));
    CHECK_FALSE(colours(5, false));
    CHECK_FALSE(colours(1, true));
    CHECK(colours(2, true));
    CHECK(colours(5, true));
    CHECK_FALSE(colours(6, true));

    // No colour is put in the place of one that cannot be read.
    for (const json& bad : {json("red"), json("FF8000"), json("#FF80"), json("#FF8000FF"), json("#GG8000"), json(7), json(nullptr)}) {
        INFO(bad.dump());
        CHECK_FALSE(parse_filament_colour({{"slot", 0}, {"colours", bad}}).why.empty());
        CHECK_FALSE(parse_filament_colour({{"slot", 0}, {"colours", json::array({"#FF8000", bad})}}).why.empty());
    }
    CHECK_FALSE(parse_filament_colour("#FF8000").why.empty());
    CHECK_FALSE(parse_filament_colour({{"colours", "#FF8000"}}).why.empty());
    CHECK_FALSE(parse_filament_colour({{"slot", 0}}).why.empty());
    CHECK_FALSE(parse_filament_colour({{"slot", -1}, {"colours", "#FF8000"}}).why.empty());
    CHECK_FALSE(parse_filament_colour({{"slot", 0}, {"colours", "#FF8000"}, {"gradient", 1}}).why.empty());
    CHECK_FALSE(parse_filament_colour({{"slot", 0}, {"colours", "#FF8000"}, {"split", "30|70"}}).why.empty());
}

TEST_CASE("filament_colour is set through project_set_settings in agent test mode only", "[Mcp][McpSettingsPages]")
{
    CHECK(is_project_setting_key("filament_colour"));
    CHECK_FALSE(is_project_config_key("filament_colour")); // never written straight into the project config
    const json colour{{"slot", 0}, {"colours", json::array({"#FF0000", "#0000FF"})}};
    const json call{{"values", {{"filament_colour", colour}}}};
    CHECK(check("project_set_settings", call).empty());
    {
        const Slic3r::AgentTestMode::ScopedForTests off(false);
        CHECK(code_of("settings_set", call) == "project_key");
        CHECK(code_of("project_set_settings", call) == "not_test_mode");
        CHECK(code_of("project_set_settings", {{"values", {{"filament_colour", "#FF0000"}}}}) == "invalid_value");
        CHECK(code_of("project_set_settings", {{"values", {{"filament_colour", colour}, {"flush_multiplier", 1}}}}) == "invalid_argument");
        CHECK(code_of("project_set_settings", {{"plate", 0}, {"values", {{"filament_colour", colour}}}}) == "invalid_argument");
    }
    const Slic3r::AgentTestMode::ScopedForTests on(true);
    CHECK(code_of("project_set_settings", call) == "no_ui");
}

TEST_CASE("an open drop-down list names its rows and scrolls to one", "[Mcp][McpSettingsPages]")
{
    PlainWxApp            wx_app;
    auto*                 frame = new wxFrame(nullptr, wxID_ANY, "list", wxDefaultPosition, wxSize(300, 200));
    std::vector<wxString> texts, tips(40);
    std::vector<wxBitmap> icons(40), stars(40);
    std::vector<char>     disabled(40, 0);
    for (int i = 0; i < 40; ++i)
        texts.push_back(wxString::Format("Preset %d", i));
    texts[0] = "Favorites";
    texts[5] = texts[2]; // the same preset as a favourite and in its group
    disabled[0] = disabled[7] = 1;
    for (int i : {2, 5, 7, 39})
        stars[size_t(i)] = wxBitmap(16, 16);
    const bool filter = GENERATE(false, true);
    {
        DropDown list(frame, texts, tips, icons, DD_NO_CHECK_ICON);
        list.SetItemExtras(&stars, &disabled);
        list.EnableTypeToFilter(filter);
        list.SetUseContentWidth(true); // measures the rows
        list.SetSelection(5);

        const auto of = [&list](const std::string& kind, int item) {
            for (const AgentRegion& region : drop_down_regions(list))
                if (region.kind == kind && region.item == item)
                    return std::optional<AgentRegion>(region);
            return std::optional<AgentRegion>();
        };
        CHECK(drop_down_regions(list).size() == 44);
        REQUIRE(of("heading", 0));
        CHECK(std::string(of("heading", 0)->no_click) != "");
        CHECK(of("row", 2)->checked == -1);
        CHECK(of("row", 5)->checked == 1);
        CHECK(of("row", 5)->label == "Preset 2");
        CHECK(region_name(*of("row", 2)) != region_name(*of("row", 5)));
        CHECK(of("row", 5)->enabled);
        CHECK_FALSE(of("row", 7)->enabled);
        CHECK(std::string(of("row", 7)->no_click) != "");
        CHECK_FALSE(of("favorite_star", 1));
        // A click on the row does not land on its star.
        REQUIRE(of("favorite_star", 5));
        CHECK_FALSE(of("favorite_star", 5)->rect.Contains(of("row", 5)->at));
        CHECK(of("favorite_star", 5)->rect.Contains(of("favorite_star", 5)->at));

        // The list shows 15 rows and a half; the last one is reached by scrolling, and then the first is out.
        const wxRect shown(list.GetClientSize());
        CHECK(shown.Contains(of("row", 1)->at));
        CHECK_FALSE(shown.Contains(of("row", 39)->at));
        CHECK_FALSE(shown.Contains(of("favorite_star", 39)->at));
        CHECK(list.ScrollToItem(39));
        CHECK(shown.Contains(of("row", 39)->at));
        CHECK(shown.Contains(of("favorite_star", 39)->at));
        CHECK_FALSE(shown.Contains(of("row", 1)->at));
        CHECK_FALSE(list.ScrollToItem(39)); // it is there: nothing moves
        CHECK_FALSE(list.ScrollToItem(40)); // no such row
        CHECK(list.ScrollToItem(1));
        CHECK(shown.Contains(of("row", 1)->at));
    }
    frame->Destroy();
}
