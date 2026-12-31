#include <catch2/catch.hpp>

// Edge (mcp gaps PR-16): what layer_command refuses (LayerCommandRules.hpp): what the Preview's layer slider does not
// offer at that layer.

#include "slic3r/GUI/Mcp/LayerCommandRules.hpp"

#include <string>

using namespace Slic3r;
using namespace Slic3r::GUI::Mcp;
using Action = LayerCommand::Action;

namespace {

LayerMenu open_menu(int filaments = 2)
{
    LayerMenu menu;
    menu.enabled             = true;
    menu.can_change_filament = true;
    menu.has_template        = true;
    menu.filaments           = filaments;
    return menu;
}

LayerMenu holding(CustomGCode::Type type)
{
    LayerMenu menu = open_menu();
    menu.item      = type;
    return menu;
}

std::string code(Action action, CustomGCode::Type type, const LayerMenu& menu, int filament = 0, const std::string& gcode = {})
{
    return check_layer_command(LayerCommand{action, type, filament, gcode}, menu).code;
}

} // namespace

TEST_CASE("layer_command adds what the slider's menu adds", "[McpLayerCommand]")
{
    CHECK(code(Action::Add, CustomGCode::PausePrint, open_menu()) == "");
    CHECK(code(Action::Add, CustomGCode::Template, open_menu()) == "");
    CHECK(code(Action::Add, CustomGCode::Custom, open_menu(), 0, "M117 hi") == "");
    CHECK(code(Action::Add, CustomGCode::ToolChange, open_menu(), 2) == "");
    CHECK(code(Action::Add, CustomGCode::Unknown, open_menu()) == "invalid_argument");
    // Not in the menu.
    CHECK(code(Action::Add, CustomGCode::ColorChange, open_menu(), 0) == "unsupported");
    // A layer holds one.
    CHECK(code(Action::Add, CustomGCode::PausePrint, holding(CustomGCode::PausePrint)) == "already_there");
    CHECK(code(Action::Add, CustomGCode::ToolChange, holding(CustomGCode::PausePrint), 2) == "already_there");
}

TEST_CASE("layer_command refuses what the slider greys or leaves out", "[McpLayerCommand]")
{
    LayerMenu menu = open_menu();
    menu.enabled   = false; // G-code opened on its own
    for (Action action : {Action::Add, Action::Change, Action::Remove})
        CHECK(code(action, CustomGCode::PausePrint, menu) == "menu_disabled");

    menu                     = open_menu();
    menu.by_object           = true;
    menu.can_change_filament = false; // as the slider has it then
    CHECK(code(Action::Add, CustomGCode::PausePrint, menu) == "by_object");
    CHECK(code(Action::Add, CustomGCode::Custom, menu, 0, "M117") == "by_object");
    CHECK(code(Action::Add, CustomGCode::Template, menu) == "by_object");
    CHECK(code(Action::Add, CustomGCode::ToolChange, menu, 2) == "by_object");

    menu              = open_menu();
    menu.has_template = false;
    CHECK(code(Action::Add, CustomGCode::Template, menu) == "no_template");

    menu                     = open_menu();
    menu.can_change_filament = false; // the plate prints with several filaments
    CHECK(code(Action::Add, CustomGCode::ToolChange, menu, 2) == "several_filaments");
    CHECK(code(Action::Add, CustomGCode::PausePrint, menu) == "");
    menu.item = CustomGCode::ToolChange;
    CHECK(code(Action::Change, CustomGCode::Unknown, menu, 2) == "several_filaments");
    CHECK(code(Action::Remove, CustomGCode::Unknown, menu) == "");

    CHECK(code(Action::Add, CustomGCode::ToolChange, open_menu(1), 1) == "one_filament");
    CHECK(code(Action::Add, CustomGCode::ToolChange, open_menu(), 3) == "no_such_filament");
    CHECK(code(Action::Add, CustomGCode::ToolChange, open_menu(), 0) == "invalid_argument");
    CHECK(code(Action::Add, CustomGCode::ToolChange, open_menu(), -1) == "invalid_argument");
}

TEST_CASE("layer_command takes custom G-code up to its limit", "[McpLayerCommand]")
{
    const auto with = [](const std::string& gcode) { return code(Action::Add, CustomGCode::Custom, open_menu(), 0, gcode); };
    CHECK(with("") == "invalid_argument");
    CHECK(with(std::string(3000, 'G')) == ""); // more than the slider's box once held
    CHECK(with(std::string(kLayerGcodeMax, 'G')) == "");
    CHECK(with(std::string(kLayerGcodeMax + 1, 'G')) == "invalid_argument");
    CHECK(with(std::string("M1\0M2", 5)) == "invalid_argument");
    CHECK(with("M1\nM2") == "");
    // Text and filament go with their own kind only.
    CHECK(code(Action::Add, CustomGCode::PausePrint, open_menu(), 0, "M1") == "invalid_argument");
    CHECK(code(Action::Add, CustomGCode::PausePrint, open_menu(), 2) == "invalid_argument");
}

TEST_CASE("layer_command changes and removes what is there", "[McpLayerCommand]")
{
    for (Action action : {Action::Change, Action::Remove})
        CHECK(code(action, CustomGCode::Unknown, open_menu()) == "nothing_there");
    for (CustomGCode::Type type : {CustomGCode::PausePrint, CustomGCode::Custom, CustomGCode::Template, CustomGCode::ToolChange, CustomGCode::ColorChange}) {
        INFO(layer_command_name(type));
        CHECK(code(Action::Remove, CustomGCode::Unknown, holding(type)) == "");
        CHECK(code(Action::Remove, type, holding(type)) == "");
        CHECK(layer_command_type(layer_command_name(type)) == type);
    }
    CHECK(code(Action::Remove, CustomGCode::Custom, holding(CustomGCode::PausePrint)) == "wrong_type");
    CHECK(code(Action::Remove, CustomGCode::Unknown, holding(CustomGCode::ToolChange), 2) == "invalid_argument");

    CHECK(code(Action::Change, CustomGCode::Unknown, holding(CustomGCode::Custom), 0, "M118 x") == "");
    CHECK(code(Action::Change, CustomGCode::Unknown, holding(CustomGCode::Custom)) == "invalid_argument");
    CHECK(code(Action::Change, CustomGCode::Unknown, holding(CustomGCode::Custom), 2, "M118 x") == "invalid_argument");
    CHECK(code(Action::Change, CustomGCode::ToolChange, holding(CustomGCode::ToolChange), 1) == "");
    CHECK(code(Action::Change, CustomGCode::Unknown, holding(CustomGCode::ToolChange), 1, "M1") == "invalid_argument");
    CHECK(code(Action::Change, CustomGCode::Unknown, holding(CustomGCode::PausePrint)) == "unsupported");
    CHECK(layer_command_type("") == CustomGCode::Unknown);
    CHECK(layer_command_type("post_process") == CustomGCode::Unknown);
}
