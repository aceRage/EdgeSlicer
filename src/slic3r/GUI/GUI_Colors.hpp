#ifndef slic3r_GUI_Colors_hpp_
#define slic3r_GUI_Colors_hpp_

#include "imgui/imgui.h"
#include "libslic3r/Color.hpp"
#include "libvgcode/include/Types.hpp"
#include <array>
#include <string>

enum RenderCol_ {
    RenderCol_3D_Background = 0,
    RenderCol_Plate_Unselected,
    RenderCol_Plate_Selected,
    RenderCol_Plate_Default,
    RenderCol_Plate_Line_Top,
    RenderCol_Plate_Line_Bottom,
    RenderCol_Model_Disable,
    RenderCol_Model_Unprintable,
    RenderCol_Model_Neutral,
    RenderCol_Part,
    RenderCol_Modifier,
    RenderCol_Negtive_Volume,
    RenderCol_Support_Enforcer,
    RenderCol_Support_Blocker,
    RenderCol_Axis_X,
    RenderCol_Axis_Y,
    RenderCol_Axis_Z,
    RenderCol_Grabber_X,
    RenderCol_Grabber_Y,
    RenderCol_Grabber_Z,
    RenderCol_Flatten_Plane,
    RenderCol_Flatten_Plane_Hover,
    RenderCol_Count,
};

typedef int RenderCol;

namespace Slic3r {

class RenderColor {
public:
    static ImVec4      colors[RenderCol_Count];
};
const char* GetRenderColName(RenderCol idx);

namespace GUI {

// Color sets of the "ui_color_set" preference, stored by name. Deutan covers deuteranopia and protanopia,
// Tritan covers tritanopia. "default" (and an empty or unknown value) keeps Edge's current colors.
enum class UIColorSet : unsigned char { Default, Deutan, Protan, Tritan, Count };

// Colors that depend on the color set, defined by make_ui_colors() in GUI_Colors.cpp
struct UIColors
{
    std::array<ColorRGBA, 3> axes;         // X, Y, Z
    ColorRGBA                enforcer;     // positive brush
    ColorRGBA                blocker;      // negative brush
    ColorRGBA                eraser;       // painting cursor while erasing
    ColorRGB                 overhang;     // overhang highlight
    std::array<ColorRGBA, 2> measure_pair; // 1st and 2nd selection of measure and assembly
    std::array<ColorRGBA, 2> cut_pair;     // upper and lower part of cut
    std::array<ColorRGBA, 4> inset_slots;  // the depths of the Inset tool; each clearly lighter or darker than the others, also in the shades below
    ColorRGBA                open_top;     // the No top layers tool, unlike the brushes and all the depths above
    libvgcode::Palette       ranges;       // color scales of the sliced preview
};

// "Show result" of the Inset tool draws a pocket in the color of its depth, the floor darker and the walls darker still.
constexpr float INSET_FLOOR_SHADE = 0.7f;
constexpr float INSET_WALL_SHADE  = 0.45f;
inline ColorRGBA shaded(const ColorRGBA &color, float shade) { return { shade * color.r(), shade * color.g(), shade * color.b(), color.a() }; }

// The color set in use and its colors
UIColorSet      ui_color_set();
const UIColors& ui_colors();
// Makes the set stored as `name` by the preference the one in use
void            set_ui_color_set(const std::string& name);
// Picks the colors of the light or dark mode
void            set_ui_dark_mode(bool is_dark);
// Copies the active set onto the legacy axis, grabber and brush statics
void            sync_ui_color_legacy();

} // namespace GUI

}

#endif
