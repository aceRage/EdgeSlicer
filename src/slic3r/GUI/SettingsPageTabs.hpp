#ifndef slic3r_GUI_SettingsPageTabs_hpp_
#define slic3r_GUI_SettingsPageTabs_hpp_

// Edge: the sidebar's settings pages (Quality, Strength, ...) as icons that stick out of the sidebar's edge into the 3D
// view, like the index tabs of a folder. The view draws them itself, so its own menus, panels and tooltips go over them
// as over its other controls. What they show comes from the ParamsPanel each frame; the pages stay the Tab's own.

#include "GLTexture.hpp"
#include "Widgets/TabRailLayout.hpp"

#include <imgui/imgui.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI {

class ImGuiWrapper;

class SettingsPageTabs
{
public:
    using Side = TabRailLayout::Side;

    using Page    = TabRailLayout::Page;
    using Content = TabRailLayout::Content;

    struct Icon
    {
        ImTextureID texture = nullptr;
        int         width   = 0;
        int         height  = 0;
    };
    // The icon `height` pixels high: in its own colours, or all of it white for the page that is shown.
    using IconSource = std::function<Icon(const std::string &icon, int height, bool dark, bool white)>;

    // Before the frame's windows, which keep clear of the icons. `room` is the view's, and content.top is in it.
    void place(Content content, const TabRailLayout::Room &room, float scale);
    void hide() { m_rail = {}; }

    bool                       shown() const { return m_rail.side != Side::None; }
    const TabRailLayout::Rail &rail() const { return m_rail; }
    // How much of the view's width the icons take at this side of it.
    float inset(Side side) const { return shown() && m_rail.side == side ? m_rail.box.width + m_metrics.space : 0.f; }

    // Draws them in an ImGui window of their own; returns the page that was clicked, or -1.
    int render(ImGuiWrapper &imgui, bool dark, const ImVec4 &changes_colour, const IconSource &icons);
    int render(ImGuiWrapper &imgui, bool dark, const ImVec4 &changes_colour);
    // The page that was right-clicked in the last frame, or -1.
    int right_clicked() const { return m_right_clicked; }

private:
    Icon load_icon(const std::string &icon, int height, bool dark, bool white);

    Content                m_content;
    TabRailLayout::Metrics m_metrics;
    TabRailLayout::Rail    m_rail;
    int                    m_right_pressed = -1; // the page the right button went down on
    int                    m_right_clicked = -1;

    struct Loaded
    {
        GLTexture texture;
        bool      ok = false;
    };
    std::map<std::string, Loaded> m_icons;
};

}} // namespace Slic3r::GUI

#endif // !slic3r_GUI_SettingsPageTabs_hpp_
