#include "SettingsPageTabs.hpp"

#include "BitmapCache.hpp"
#include "GUI.hpp"
#include "I18N.hpp"
#include "ImGuiWrapper.hpp"
#include "Widgets/StateColor.hpp"

#include <imgui/imgui_internal.h>

#include <wx/bitmap.h>
#include <wx/image.h>

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <memory>

namespace Slic3r { namespace GUI {

using namespace TabRailLayout;

void SettingsPageTabs::place(Content content, const Room &room, float scale)
{
    m_content = std::move(content);
    m_metrics = metrics_at(scale);
    m_rail    = lay_out(int(m_content.pages.size()), m_content.top, room, m_content.side, m_metrics);
}

namespace {

struct Colours
{
    ImU32 ground, line, selected, hover, ink;
};

ImU32 themed(const wxColour &colour)
{
    const wxColour c = StateColor::darkModeColorFor(colour);
    return IM_COL32(c.Red(), c.Green(), c.Blue(), 255);
}

// The sidebar's own in each theme, so the icons look like a part of it.
Colours colours()
{
    return {themed(*wxWHITE), themed(wxColour("#CECECE")), themed(wxColour("#009688")), themed(wxColour("#E5F0EE")), themed(wxColour("#323A3D"))};
}

// Round at the outer corners; no line where it meets the sidebar.
void draw_ground(ImDrawList &list, const Rail &rail, const Metrics &m, const Colours &c, float line)
{
    const Box &  b     = rail.box;
    const bool   left  = rail.side == Side::Left;
    const float  half  = line / 2;
    const float  inner = left ? b.x : b.right();
    const float  outer = left ? b.right() - half : b.x + half;
    const float  y0    = b.y + half, y1 = b.bottom() - half;
    const float  r     = std::min(m.radius, b.height / 2);
    const float  pi    = IM_PI;
    list.AddRectFilled({b.x, b.y}, {b.right(), b.bottom()}, c.ground, r, left ? ImDrawFlags_RoundCornersRight : ImDrawFlags_RoundCornersLeft);
    list.PathLineTo({inner, y0});
    if (left) {
        list.PathArcTo({outer - r, y0 + r}, r, -pi / 2, 0.f);
        list.PathArcTo({outer - r, y1 - r}, r, 0.f, pi / 2);
    } else {
        list.PathArcTo({outer + r, y0 + r}, r, -pi / 2, -pi);
        list.PathArcTo({outer + r, y1 - r}, r, pi, pi / 2);
    }
    list.PathLineTo({inner, y1});
    list.PathStroke(c.line, 0, line);
}

void draw_text(ImDrawList &list, const Box &box, const std::string &text, float size, ImU32 ink)
{
    const ImVec2 extent = ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.f, text.c_str());
    list.AddText(ImGui::GetFont(), size, {std::round(box.x + (box.width - extent.x) / 2), std::round(box.y + (box.height - extent.y) / 2)}, ink, text.c_str());
}

std::string first_letter(const std::string &name)
{
    size_t end = name.empty() ? 0 : 1;
    while (end < name.size() && (static_cast<unsigned char>(name[end]) & 0xC0) == 0x80)
        ++end;
    return name.substr(0, end);
}

} // namespace

int SettingsPageTabs::render(ImGuiWrapper &imgui, bool dark, const ImVec4 &changes_colour, const IconSource &icons)
{
    m_right_clicked = -1;
    if (!shown()) {
        m_right_pressed = -1;
        return -1;
    }
    const Metrics &m       = m_metrics;
    const Colours  c       = colours();
    const float    line    = m.gap;
    const ImU32    changed = ImGui::GetColorU32(changes_colour);
    const bool     dark_ink = dark_ink_on(uint8_t(changes_colour.x * 255), uint8_t(changes_colour.y * 255), uint8_t(changes_colour.z * 255));

    ImGui::SetNextWindowPos({m_rail.box.x, m_rail.box.y}, ImGuiCond_Always);
    ImGui::SetNextWindowSize({m_rail.box.width, m_rail.box.height}, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {0.f, 0.f});
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, {1.f, 1.f});
    imgui.begin(std::string("##settings_page_tabs"),
                ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoScrollWithMouse);
    imgui.name_window("Settings pages");

    ImDrawList &list = *ImGui::GetWindowDrawList();
    draw_ground(list, m_rail, m, c, line);

    int clicked = -1, hovered = -1;
    for (int i = 0; i < int(m_content.pages.size()); ++i) {
        const Page &page = m_content.pages[i];
        const bool  sel  = i == m_content.selected;
        const Box   cell = cell_box(m_rail, i);
        ImGui::SetCursorScreenPos({cell.x, cell.y});
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("page", {cell.width, cell.height}))
            clicked = i;
        const bool hover = ImGui::IsItemHovered();
        imgui.record_named_item(page.name, "button", sel ? 1 : 0);
        ImGui::PopID();
        if (hover)
            hovered = i;

        const float inset = 3 * m.gap;
        if (sel || hover)
            list.AddRectFilled({cell.x + inset, cell.y + m.gap}, {cell.right() - inset, cell.bottom() - m.gap}, sel ? c.selected : c.hover, m.radius / 2);

        const Mark mark     = mark_for(page.changes, cell.height, m);
        const Box  icon_at  = icon_box(cell, mark, m);
        const Icon icon     = page.icon.empty() || !icons ? Icon() : icons(page.icon, int(m.icon), dark, sel);
        if (icon.texture != nullptr && icon.width > 0 && icon.height > 0) {
            const float w = m.icon * icon.width / icon.height;
            const float x = std::round(icon_at.x + (icon_at.width - w) / 2);
            list.AddImage(icon.texture, {x, icon_at.y}, {x + w, icon_at.bottom()});
        } else
            draw_text(list, icon_at, first_letter(page.name), m.icon * 0.9f, sel ? IM_COL32_WHITE : c.ink);

        if (mark == Mark::Number) {
            const std::string text  = badge_text(page.changes);
            const float       size  = m.badge * 0.95f;
            const Box         badge = mark_box(cell, mark, ImGui::GetFont()->CalcTextSizeA(size, FLT_MAX, 0.f, text.c_str()).x, m);
            list.AddRectFilled({badge.x, badge.y}, {badge.right(), badge.bottom()}, changed, badge.height / 2);
            draw_text(list, badge, text, size, dark_ink ? IM_COL32(0x20, 0x20, 0x20, 255) : IM_COL32_WHITE);
        } else if (mark == Mark::Dot) {
            const Box dot = mark_box(cell, mark, 0.f, m);
            list.AddCircleFilled({dot.x + dot.width / 2, dot.y + dot.height / 2}, dot.width / 2, changed);
        }
    }
    // A right-click as the tabs take it: pressed and released on one icon.
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right))
        m_right_pressed = hovered;
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
        if (hovered == m_right_pressed)
            m_right_clicked = hovered;
        m_right_pressed = -1;
    }
    imgui.end();
    ImGui::PopStyleVar(3);

    if (hovered >= 0) {
        const Page &page = m_content.pages[hovered];
        std::string text = page.name;
        if (page.changes > 0)
            text += "\n" + into_u8(wxString::Format(_L_PLURAL("%d setting changed", "%d settings changed", page.changes), page.changes));
        // Beside the icons: at the mouse the view's right edge pushes it over the icon below.
        const bool left = m_rail.side == Side::Left;
        const Box  cell = cell_box(m_rail, hovered);
        ImGui::SetNextWindowPos({left ? cell.right() + m.space : cell.x - m.space, cell.y + cell.height / 2}, ImGuiCond_Always, {left ? 0.f : 1.f, 0.5f});
        imgui.tooltip(text, ImGui::GetFontSize() * 20.f);
    }
    return clicked;
}

int SettingsPageTabs::render(ImGuiWrapper &imgui, bool dark, const ImVec4 &changes_colour)
{
    return render(imgui, dark, changes_colour, [this](const std::string &icon, int height, bool dark, bool white) { return load_icon(icon, height, dark, white); });
}

SettingsPageTabs::Icon SettingsPageTabs::load_icon(const std::string &icon, int height, bool dark, bool white)
{
    const std::string key = icon + "|" + std::to_string(height) + (white ? "|w" : dark ? "|d" : "|l") + "|" + std::to_string(themed(wxColour("#009688"))) + "|" +
                            std::to_string(themed(wxColour("#323A3D"))); // a UI theme has its own
    auto              it  = m_icons.find(key);
    if (it == m_icons.end()) {
        if (m_icons.size() > 100) // sizes and themes that are gone
            m_icons.clear();
        it = m_icons.try_emplace(key).first;
        BitmapCache     cache;
        const wxBitmap *bitmap = cache.load_svg(icon, 0, height, false, dark && !white);
        if (bitmap != nullptr && bitmap->IsOk()) {
            const wxImage image = bitmap->ConvertToImage();
            const int     w = image.GetWidth(), h = image.GetHeight();
            std::vector<unsigned char> rgba(size_t(w) * h * 4);
            for (int i = 0; i < w * h; ++i) {
                for (int k = 0; k < 3; ++k)
                    rgba[4 * i + k] = white ? 255 : image.GetData()[3 * i + k];
                rgba[4 * i + 3] = image.HasAlpha() ? image.GetAlpha()[i] : 255;
            }
            it->second.ok = it->second.texture.load_from_raw_data(std::move(rgba), w, h);
        }
    }
    if (!it->second.ok)
        return {};
    const GLTexture &texture = it->second.texture;
    return {(ImTextureID)(intptr_t) texture.get_id(), texture.get_width(), texture.get_height()};
}

}} // namespace Slic3r::GUI
