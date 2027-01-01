#include <catch2/catch.hpp>

// The sidebar's settings pages as icons beside the sidebar, in the 3D view (SettingsPageTabs): the layout at both edges,
// the numbers, the icon of every page, and what a frame draws, records and clicks.

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/SettingsPageIcons.hpp"
#include "slic3r/GUI/SettingsPageTabs.hpp"
#include "slic3r/GUI/Widgets/TabWrap.hpp"

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
#include <imgui/imgui_internal.h>

#include <wx/app.h>
#include <wx/frame.h>
#include <wx/init.h>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <clocale>
#include <cstdint>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

using namespace Slic3r::GUI;
using TabRailLayout::Box;
using TabRailLayout::Content;
using TabRailLayout::Mark;
using TabRailLayout::Metrics;
using TabRailLayout::Rail;
using TabRailLayout::Room;
using TabRailLayout::Side;

namespace {

const std::vector<std::string> kPages{"Quality", "Strength", "Speed", "Support", "Multimaterial", "Others", "Filament"};

struct LocaleGuard
{
    std::string saved;
    LocaleGuard()
    {
        const char* now = std::setlocale(LC_ALL, nullptr);
        saved           = now != nullptr ? now : "C";
    }
    ~LocaleGuard() { std::setlocale(LC_ALL, saved.c_str()); }
};

// A plain wxApp, not GUI_App.
void ensure_wx_app()
{
    if (wxApp::GetInstance() == nullptr) {
        wxApp::SetInstance(new wxApp());
        static wxChar  arg0[] = wxT("slic3rutils_tests");
        static wxChar* argv[] = {arg0, nullptr};
        static int     argc   = 1;
        REQUIRE(wxEntryStart(argc, argv));
    }
}

Room room_of(float width, float height) { return {width, height, 60.f, height - 128.f}; }

bool inside(const Box& in, const Box& out)
{
    return in.x >= out.x && in.y >= out.y && in.right() <= out.right() + 0.01f && in.bottom() <= out.bottom() + 0.01f;
}

// Frames of a 3D view without GL: the mouse, and what the icons drew.
struct View
{
    LocaleGuard      locale_guard;
    ImGuiWrapper     imgui;
    SettingsPageTabs tabs;
    Content          content;
    ImVec2           mouse{-1.f, -1.f};
    bool             down  = false;
    bool             right = false; // the right button
    float            width = 1000.f, height = 800.f;
    std::vector<std::tuple<std::string, int, bool, bool>> asked;

    explicit View(Side side)
    {
        ensure_wx_app();
        content = {side, 200.f, 1, {}};
        for (const std::string& name : kPages)
            content.pages.push_back({name, name == "Others" ? "" : name + "_icon", 0});
    }
    int frame(bool dark = false)
    {
        ImGuiIO& io    = ImGui::GetIO();
        io.DisplaySize = ImVec2(width, height);
        io.DeltaTime   = 1.f / 60.f;
        io.MousePos    = mouse;
        io.MouseDown[0] = down;
        io.MouseDown[1] = right;
        unsigned char* pixels = nullptr;
        int            w = 0, h = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
        ImGui::NewFrame();
        tabs.place(content, room_of(width, height), 1.f);
        const int page = tabs.render(imgui, dark, ImVec4(0.95f, 0.46f, 0.31f, 1.f), [this](const std::string& icon, int size, bool dark, bool white) {
            asked.emplace_back(icon, size, dark, white);
            return SettingsPageTabs::Icon{(ImTextureID) (intptr_t) 77, size, size};
        });
        imgui.end_frame();
        return page;
    }
    void point_at(int item)
    {
        const Box cell = TabRailLayout::cell_box(tabs.rail(), item);
        mouse          = {cell.x + cell.width / 2, cell.y + cell.height / 2};
    }
};

std::string icon_file(const std::string& icon) { return std::string(SLIC3R_TEST_RESOURCES_DIR) + "/images/" + icon + ".svg"; }

struct PageInSource
{
    std::string title, icon;
};

// The pages Tab.cpp builds between two of its functions.
std::vector<PageInSource> pages_in_source(const std::string& from, const std::string& to)
{
    const auto file = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "src" / "slic3r" / "GUI" / "Tab.cpp";
    boost::nowide::ifstream in(file.string(), std::ios::binary);
    std::string             text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t            begin = text.find(from), end = text.find(to);
    if (begin == std::string::npos || end == std::string::npos || end < begin)
        return {};
    text = text.substr(begin, end - begin);
    std::vector<PageInSource> out;
    const std::regex          call("\\n[ \\t]*(?:auto |PageShp )?page *= *add_options_page\\(L\\(\"([^\"]+)\"\\), *\"([^\"]+)\"");
    for (std::sregex_iterator it(text.begin(), text.end(), call), last; it != last; ++it)
        out.push_back({(*it)[1].str(), (*it)[2].str()});
    return out;
}

} // namespace

TEST_CASE("Page icons: every settings page of the sidebar has an icon file of its own", "[TabRail]")
{
    const auto pages = pages_in_source("void TabPrint::build()", "void TabFilament::build()");
    std::set<std::string> titles, icons;
    for (const PageInSource& page : pages) {
        INFO(page.title);
        titles.insert(page.title);
        const std::string icon = settings_page_icon(page.title, page.icon);
        REQUIRE_FALSE(icon.empty());
        CHECK(boost::filesystem::exists(icon_file(icon)));
        CHECK(icons.insert(icon).second); // no two pages look the same
    }
    for (const std::string& title : kPages)
        CHECK(titles.count(title) == 1);
    CHECK(titles.count("Frequent") == 1);
    CHECK(titles.count("Plate Settings") == 1);
    // The table names pages that are there.
    for (const SettingsPageIcon& entry : settings_page_icons())
        CHECK(titles.count(entry.title) == 1);
}

TEST_CASE("Page icons: a page that is not in the table has its own icon, or none", "[TabRail]")
{
    CHECK(settings_page_icon("Quality", "custom-gcode_quality") == "param_layer_height");
    CHECK(settings_page_icon("Speed", "custom-gcode_speed") == "custom-gcode_speed");
    CHECK(settings_page_icon("A page of a plug-in", "its_icon") == "its_icon");
    CHECK(settings_page_icon("A page of a plug-in", "empty").empty());
    CHECK(settings_page_icon("A page of a plug-in", "").empty());
}

TEST_CASE("Rail layout: beside the settings page, joined to the sidebar at either edge", "[TabRail]")
{
    const Metrics m    = TabRailLayout::metrics_at(1.f);
    const Room    room = room_of(1000, 800);
    const Rail    left = TabRailLayout::lay_out(7, 200, room, Side::Left, m);
    CHECK(left.box.x == 0);
    CHECK(left.box.y == 200);
    CHECK(left.box.width == 34);
    CHECK(left.box.height == 7 * 34 + 2 * 3); // only as high as the icons need
    const Rail right = TabRailLayout::lay_out(7, 200, room, Side::Right, m);
    CHECK(right.box.right() == 1000);
    CHECK(right.box.y == left.box.y);
    CHECK(right.box.height == left.box.height);
    // It follows the page, but not under the toolbars or over the view cube.
    CHECK(TabRailLayout::lay_out(7, 320, room, Side::Left, m).box.y == 320);
    CHECK(TabRailLayout::lay_out(7, -500, room, Side::Left, m).box.y == room.top);
    CHECK(TabRailLayout::lay_out(7, 5000, room, Side::Left, m).box.bottom() == room.bottom);
    // Nothing to show, or nowhere.
    CHECK(TabRailLayout::lay_out(0, 200, room, Side::Left, m).side == Side::None);
    CHECK(TabRailLayout::lay_out(7, 200, room, Side::None, m).side == Side::None);
    CHECK(TabRailLayout::lay_out(7, 200, room_of(20, 800), Side::Left, m).side == Side::None);
}

TEST_CASE("Rail layout: every icon is in the view, however low the window is, at every scale", "[TabRail]")
{
    for (const float scale : {1.f, 1.25f, 1.5f, 2.f}) {
        const Metrics m = TabRailLayout::metrics_at(scale);
        for (int count = 1; count <= 12; ++count) {
            bool  in_view = true, apart = true, one_column = true, cells_ok = true;
            for (float height = 1200 * scale; height >= 12 * m.cell_min + 2 * m.pad; height -= 1) {
                Room room{1000 * scale, height, 60 * scale, height - 128 * scale};
                const Rail rail = TabRailLayout::lay_out(count, 250 * scale, room, Side::Left, m);
                in_view &= inside(rail.box, {0, 0, room.width, room.height});
                cells_ok &= rail.cell <= m.cell && rail.cell >= m.cell_min;
                // While they fit there at all they keep out of the lower corner.
                if (room.bottom - room.top >= count * m.cell_min + 2 * m.pad)
                    in_view &= rail.box.bottom() <= room.bottom && rail.box.y >= room.top;
                Box last;
                for (int i = 0; i < count; ++i) {
                    const Box cell = TabRailLayout::cell_box(rail, i);
                    in_view &= inside(cell, rail.box);
                    one_column &= cell.x == 0;
                    apart &= i == 0 || !cell.meets(last);
                    last = cell;
                }
            }
            INFO("scale " << scale << ", " << count << " pages");
            CHECK(in_view);
            CHECK(apart);
            CHECK(one_column);
            CHECK(cells_ok);
        }
    }
}

TEST_CASE("Rail layout: the number never covers the icon", "[TabRail]")
{
    for (const float scale : {1.f, 1.25f, 1.5f, 1.75f, 2.f, 2.5f, 3.f}) {
        const Metrics m = TabRailLayout::metrics_at(scale);
        for (float height = m.cell_min; height <= m.cell; ++height) {
            INFO("scale " << scale << ", cell " << height);
            const Box  cell{m.width, 3 * height, m.width, height};
            const Mark mark = TabRailLayout::mark_for(5, height, m);
            CHECK(TabRailLayout::mark_for(0, height, m) == Mark::None);
            const Box icon = TabRailLayout::icon_box(cell, mark, m);
            CHECK(inside(icon, cell));
            for (float text = 1; text <= m.width; text += 3) {
                const Box badge = TabRailLayout::mark_box(cell, mark, text, m);
                CHECK_FALSE(badge.meets(icon));
                CHECK(inside(badge, cell));
            }
        }
        // There is room for the number where the cells have their full height.
        CHECK(TabRailLayout::mark_for(5, m.cell, m) == Mark::Number);
        CHECK(TabRailLayout::mark_for(5, m.cell_min, m) == Mark::Dot);
    }
}

TEST_CASE("Rail layout: the number's text and its ink", "[TabRail]")
{
    using TabRailLayout::badge_text;
    CHECK(badge_text(0).empty());
    CHECK(badge_text(-1).empty());
    CHECK(badge_text(1) == "1");
    CHECK(badge_text(99) == "99");
    CHECK(badge_text(100) == "99+");
    CHECK(TabRailLayout::dark_ink_on(0xF1, 0x75, 0x4E));       // the changes' orange
    CHECK_FALSE(TabRailLayout::dark_ink_on(0x00, 0x96, 0x88)); // the accent, light and dark
    CHECK_FALSE(TabRailLayout::dark_ink_on(0x00, 0x67, 0x5B));
    CHECK(TabRailLayout::dark_ink_on(255, 255, 0));
}

TEST_CASE("Page icons in the view: a click gives the page, at both edges", "[TabRail]")
{
    for (const Side side : {Side::Left, Side::Right}) {
        View v(side);
        v.frame();
        v.frame();
        CHECK(v.tabs.shown());
        // The view's own panels keep clear of them, on that side only.
        CHECK(v.tabs.inset(side) == 40.f);
        CHECK(v.tabs.inset(side == Side::Left ? Side::Right : Side::Left) == 0.f);
        for (const int item : {4, 0, 6}) {
            v.point_at(item);
            CHECK(v.frame() == -1);
            CHECK(ImGui::GetIO().WantCaptureMouse); // not the model behind it
            v.down = true;
            CHECK(v.frame() == -1);
            v.down = false;
            CHECK(v.frame() == item);
            CHECK(v.frame() == -1);
        }
        // Beside, over and under them the view has the mouse.
        const Box box = v.tabs.rail().box;
        for (const ImVec2& at : {ImVec2(side == Side::Left ? box.right() + 2 : box.x - 2, box.y + 50), ImVec2(box.x + 10, box.y - 3), ImVec2(box.x + 10, box.bottom() + 3)}) {
            v.mouse = at;
            v.frame();
            v.frame();
            CHECK_FALSE(ImGui::GetIO().WantCaptureMouse);
        }
        v.tabs.hide();
        CHECK_FALSE(v.tabs.shown());
        CHECK(v.tabs.inset(side) == 0.f);
    }
}

TEST_CASE("Page icons in the view: the name is beside the icons, not on them, at both edges", "[TabRail]")
{
    for (const Side side : {Side::Left, Side::Right}) {
        View v(side);
        v.content.pages[4].changes = 3;
        v.frame();
        v.frame();
        v.point_at(4);
        for (int i = 0; i < 4; ++i) // its size is known after the first
            v.frame();
        const ImGuiWindow* tip = nullptr;
        for (const ImGuiWindow* window : ImGui::GetCurrentContext()->Windows)
            if ((window->Flags & ImGuiWindowFlags_Tooltip) != 0 && window->WasActive)
                tip = window;
        REQUIRE(tip != nullptr);
        const Box name{tip->Pos.x, tip->Pos.y, tip->Size.x, tip->Size.y};
        CHECK(name.width > 20);
        CHECK_FALSE(name.meets(v.tabs.rail().box));
        CHECK(inside(name, {0, 0, v.width, v.height}));
    }
}

TEST_CASE("Page icons in the view: rounded outside, joined inside, and the icons asked for", "[TabRail]")
{
    for (const Side side : {Side::Left, Side::Right})
        for (const bool dark : {false, true}) {
            View v(side);
            v.content.pages[0].changes = 13;
            v.content.pages[2].changes = 128;
            v.frame(dark);
            v.asked.clear();
            v.frame(dark);
            // One icon a page, 18 high; white on the page that is shown; none for the page without one (a letter).
            REQUIRE(v.asked.size() == kPages.size() - 1);
            for (const auto& [icon, size, for_dark, white] : v.asked) {
                CHECK(icon != "");
                CHECK(size == 18);
                CHECK(for_dark == dark);
                CHECK(white == (icon == "Strength_icon"));
            }
            const ImGuiWindow* window = ImGui::FindWindowByName("##settings_page_tabs");
            REQUIRE(window != nullptr);
            const Box box = v.tabs.rail().box;
            int       images = 0, sharp = 0;
            bool      out    = false;
            for (const ImDrawCmd& cmd : window->DrawList->CmdBuffer)
                images += cmd.TextureId == (ImTextureID) (intptr_t) 77 && cmd.ElemCount > 0;
            CHECK(images > 0);
            for (const ImDrawVert& vert : window->DrawList->VtxBuffer) {
                const bool top = std::abs(vert.pos.y - box.y) < 1.f, bottom = std::abs(vert.pos.y - box.bottom()) < 1.f;
                const bool outer = std::abs(vert.pos.x - (side == Side::Left ? box.right() : box.x)) < 1.f;
                const bool inner = std::abs(vert.pos.x - (side == Side::Left ? box.x : box.right())) < 1.f;
                out |= (top || bottom) && outer;
                sharp += (top || bottom) && inner;
            }
            CHECK_FALSE(out); // the outer corners are cut off
            CHECK(sharp > 0);
        }
}

TEST_CASE("Page icons in the view: the MCP tools find them by name", "[TabRail][Mcp]")
{
    View v(Side::Left);
    int  owner = 0;
    v.imgui.set_item_recording(true);
    v.imgui.set_frame_owner(&owner);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = true;
        ctx->TestEngine          = &v.imgui;
    }
    v.frame();
    std::vector<std::string> names;
    for (const ImGuiWrapper::RecordedItem& item : v.imgui.recorded_items(&owner))
        if (item.window == "##settings_page_tabs")
            names.push_back(item.name);
    CHECK(names == kPages);
    if (ImGuiContext* ctx = ImGui::GetCurrentContext()) {
        ctx->TestEngineHookItems = false;
        ctx->TestEngine          = nullptr;
    }
}

TEST_CASE("Page icons: a hidden strip still has the pages, the one shown and the numbers", "[TabRail]")
{
    LocaleGuard locale_guard;
    ensure_wx_app();
    auto*            frame = new wxFrame(nullptr, wxID_ANY, "pages"); // never shown
    auto*            strip = new TabWrap(frame, wxID_ANY);
    std::vector<int> changed;
    strip->Bind(wxEVT_TAB_SEL_CHANGED, [&changed](wxCommandEvent& e) { changed.push_back(e.GetInt()); });
    for (const std::string& name : kPages)
        strip->AppendItem(wxString::FromUTF8(name.c_str()));
    strip->SetItemIcon(0, "param_layer_height");
    strip->SetItemIcon(99, "nowhere");
    strip->SetItemChanges(0, 13);
    strip->Hide();
    strip->SelectItem(4);
    CHECK(strip->GetSelection() == 4);
    CHECK(changed == std::vector<int>{4});
    CHECK(strip->GetItemIcon(0) == "param_layer_height");
    CHECK(strip->GetItemIcon(1).empty());
    CHECK(strip->GetItemIcon(99).empty());
    CHECK(strip->GetItemChanges(0) == 13);
    strip->DeleteItem(0);
    CHECK(strip->GetItemIcon(0).empty());
    frame->Destroy();
}

TEST_CASE("Page icons: a right-click names its page and does not open it", "[TabRail]")
{
    View view(Side::Left);
    view.frame();
    view.frame();
    CHECK(view.tabs.right_clicked() == -1);

    view.point_at(2);
    view.frame();
    view.right = true;
    CHECK(view.frame() == -1);
    CHECK(view.tabs.right_clicked() == -1); // on the release, as the tabs
    view.right = false;
    CHECK(view.frame() == -1);
    CHECK(view.tabs.right_clicked() == 2);
    view.frame();
    CHECK(view.tabs.right_clicked() == -1); // once

    // Pressed on one icon and released on another, or beside them.
    view.right = true;
    view.frame();
    view.point_at(4);
    view.right = false;
    view.frame();
    CHECK(view.tabs.right_clicked() == -1);
    view.right = true;
    view.frame();
    view.mouse = {600.f, 400.f};
    view.right = false;
    view.frame();
    CHECK(view.tabs.right_clicked() == -1);
    // Pressed in the view, released on an icon.
    view.right = true;
    view.frame();
    view.point_at(1);
    view.right = false;
    view.frame();
    CHECK(view.tabs.right_clicked() == -1);
}
