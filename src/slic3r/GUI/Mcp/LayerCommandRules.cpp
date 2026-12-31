#include "LayerCommandRules.hpp"

namespace Slic3r { namespace GUI { namespace Mcp {

using CustomGCode::Type;

namespace {

LayerCommandRefusal refuse(const char* code, std::string message) { return LayerCommandRefusal{code, std::move(message)}; }

LayerCommandRefusal check_filament(const LayerCommand& command, const LayerMenu& menu)
{
    if (menu.filaments < 2)
        return refuse("one_filament", "The slider offers Change Filament only with two or more filaments in the list");
    if (!menu.can_change_filament)
        return refuse(menu.by_object ? "by_object" : "several_filaments",
                      menu.by_object ? "Change Filament is grey while the plate prints several objects one by one" :
                                       "Change Filament is grey: the plate prints with more than one filament already");
    if (command.filament < 1)
        return refuse("invalid_argument", "filament_change needs `filament`, 1-based");
    if (command.filament > menu.filaments)
        return refuse("no_such_filament", "There is no filament " + std::to_string(command.filament) + ": the list has " + std::to_string(menu.filaments));
    return {};
}

LayerCommandRefusal check_gcode(const LayerCommand& command)
{
    if (command.gcode.empty())
        return refuse("invalid_argument", "custom_gcode needs `gcode`");
    if (command.gcode.size() > kLayerGcodeMax)
        return refuse("invalid_argument", "`gcode` is longer than layer_command takes (" + std::to_string(kLayerGcodeMax) + " bytes)");
    // What the slider's box cannot show: its text ends at a zero byte.
    if (command.gcode.find('\0') != std::string::npos)
        return refuse("invalid_argument", "`gcode` holds a zero byte");
    return {};
}

} // namespace

const char* layer_command_name(Type type)
{
    switch (type) {
    case Type::PausePrint:  return "pause";
    case Type::Custom:      return "custom_gcode";
    case Type::Template:    return "template";
    case Type::ToolChange:  return "filament_change";
    case Type::ColorChange: return "color_change";
    default:                return "unknown";
    }
}

Type layer_command_type(const std::string& name)
{
    for (Type type : {Type::PausePrint, Type::Custom, Type::Template, Type::ToolChange, Type::ColorChange})
        if (name == layer_command_name(type))
            return type;
    return Type::Unknown;
}

LayerCommandRefusal check_layer_command(const LayerCommand& command, const LayerMenu& menu)
{
    using Action = LayerCommand::Action;
    if (!menu.enabled)
        return refuse("menu_disabled", "G-code opened on its own has no layer menu: its layers cannot be changed");
    if (command.filament != 0 && command.type != Type::ToolChange && command.type != Type::Unknown)
        return refuse("invalid_argument", "`filament` goes with filament_change");
    if (!command.gcode.empty() && command.type != Type::Custom && command.type != Type::Unknown)
        return refuse("invalid_argument", "`gcode` goes with custom_gcode");

    if (command.action == Action::Add) {
        if (command.type == Type::Unknown)
            return refuse("invalid_argument", "add needs `type`: pause, custom_gcode, template or filament_change");
        if (command.type == Type::ColorChange)
            return refuse("unsupported", "The slider adds no colour change; a filament_change changes to another filament");
        if (menu.item)
            return refuse("already_there", std::string("The layer holds a ") + layer_command_name(*menu.item) + " already: a layer holds one; change or remove it");
        if (command.type == Type::ToolChange)
            return check_filament(command, menu);
        if (menu.by_object)
            return refuse("by_object", "The slider adds nothing while the plate prints several objects one by one");
        if (command.type == Type::Template && !menu.has_template)
            return refuse("no_template", "The printer has no template custom G-code (template_custom_gcode)");
        return command.type == Type::Custom ? check_gcode(command) : LayerCommandRefusal{};
    }

    if (!menu.item)
        return refuse("nothing_there", "The layer holds no pause, custom G-code or filament change");
    if (command.type != Type::Unknown && command.type != *menu.item)
        return refuse("wrong_type", std::string("The layer holds a ") + layer_command_name(*menu.item) + ", not a " + layer_command_name(command.type));
    if (command.action == Action::Remove)
        return command.filament != 0 || !command.gcode.empty() ? refuse("invalid_argument", "remove takes neither `filament` nor `gcode`") : LayerCommandRefusal{};

    if (*menu.item == Type::ToolChange)
        return !command.gcode.empty() ? refuse("invalid_argument", "`gcode` goes with custom_gcode") : check_filament(command, menu);
    if (*menu.item == Type::Custom)
        return command.filament != 0 ? refuse("invalid_argument", "`filament` goes with filament_change") : check_gcode(command);
    return refuse("unsupported", std::string("A ") + layer_command_name(*menu.item) + " has nothing to change: remove it and add another");
}

}}} // namespace Slic3r::GUI::Mcp
