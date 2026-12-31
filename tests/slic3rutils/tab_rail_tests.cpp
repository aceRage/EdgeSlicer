#include <catch2/catch.hpp>

// The sidebar's settings pages as a strip of icons at the side (Widgets/TabWrap in its Icons look): the layout, the
// numbers, the icon of every page, and the same items, selection and events as the tabs.

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/BitmapCache.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/SettingsPageIcons.hpp"
#include "slic3r/GUI/Widgets/StateColor.hpp"
#include "slic3r/GUI/Widgets/TabWrap.hpp"

#include <wx/app.h>
#include <wx/dcmemory.h>
#include <wx/frame.h>
#include <wx/image.h>
#include <wx/init.h>
#include <wx/sizer.h>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <clocale>
#include <cstdlib>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r::GUI;
using TabRailLayout::Box;
using TabRailLayout::Mark;
using TabRailLayout::Metrics;
using TabRailLayout::Rail;

namespace {

// The strip's sizes on a display of `percent`, as TabWrap::updateMetrics() has them.
Metrics metrics_at(int percent)
{
    auto px = [percent](int dip) { return (dip * percent + 50) / 100; };
    Metrics m;
    m.width    = px(32);
    m.cell     = px(34);
    m.cell_min = px(24);
    m.icon     = px(18);
    m.badge    = px(11);
    m.dot      = px(5);
    m.gap      = std::max(1, px(1));
    return m;
}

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

class ProbeRail : public TabWrap
{
public:
    int dpi = 96;

    explicit ProbeRail(wxWindow* parent) : TabWrap(parent, wxID_ANY, wxDefaultPosition, wxSize(420, 40), wxBORDER_NONE) {}
    wxSize  GetDPI() const override { return {dpi, dpi}; }
    wxImage painted()
    {
        wxBitmap   bitmap(GetSize().x, GetSize().y, 24);
        wxMemoryDC dc(bitmap);
        dc.SetBackground(wxBrush(StateColor::darkModeColorFor(*wxWHITE)));
        dc.Clear();
        doRender(dc);
        drawTexts(dc);
        dc.SelectObject(wxNullBitmap);
        return bitmap.ConvertToImage();
    }
};

const std::vector<std::string> kPages{"Quality", "Strength", "Speed", "Support", "Multimaterial", "Others", "Filament"};

// A plain wxApp, not GUI_App.
struct Fixture
{
    LocaleGuard      locale_guard;
    wxFrame*         frame = nullptr;
    wxWindow*        panel = nullptr;
    ProbeRail*       pages = nullptr;
    std::vector<int> changed;

    Fixture()
    {
        if (wxApp::GetInstance() == nullptr) {
            wxApp::SetInstance(new wxApp());
            static wxChar  arg0[] = wxT("slic3rutils_tests");
            static wxChar* argv[] = {arg0, nullptr};
            static int     argc   = 1;
            REQUIRE(wxEntryStart(argc, argv));
        }
        // Never shown.
        frame = new wxFrame(nullptr, wxID_ANY, "pages", wxDefaultPosition, wxSize(1000, 900));
        panel = new wxWindow(frame, wxID_ANY, wxDefaultPosition, wxSize(420, 800));
        pages = new ProbeRail(panel);
        pages->SetMinSize(wxDefaultSize); // wx makes the size a window is created with its least one
        pages->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& e) { changed.push_back(e.GetInt()); });
        pages->SetChangesTooltip([](int count) { return wxString::Format("%d changed", count); });
        for (const std::string& name : kPages)
            pages->AppendItem(wxString::FromUTF8(name.c_str()));
    }
    ~Fixture()
    {
        StateColor::SetDarkMode(false);
        frame->Destroy();
    }
    // As ParamsPanel's row does.
    void icons(int height)
    {
        pages->SetLook(TabWrap::Look::Icons);
        set_height(height);
    }
    void set_height(int height)
    {
        pages->InformFirstDirection(wxVERTICAL, height, -1);
        pages->SetSize(pages->GetBestSize().x, height);
    }
    void key(int code)
    {
        wxKeyEvent e(wxEVT_KEY_DOWN);
        e.m_keyCode = code;
        e.SetEventObject(pages);
        pages->GetEventHandler()->ProcessEvent(e);
    }
    void mouse(wxEventType type, const wxPoint& at)
    {
        wxMouseEvent e(type);
        e.m_x = at.x;
        e.m_y = at.y;
        e.SetEventObject(pages);
        pages->GetEventHandler()->ProcessEvent(e);
    }
    wxPoint middle(int item)
    {
        const wxRect rc = pages->GetItemRect(item);
        return {rc.x + rc.width / 2, rc.y + rc.height / 2};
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

TEST_CASE("Rail layout: every icon has a place, however low the window is", "[TabRail]")
{
    using TabRailLayout::lay_out;
    const Metrics m = metrics_at(100);
    CHECK(lay_out(0, 500, m).columns == 1);
    // One column with room to spare; then lower cells; then a second column.
    CHECK(lay_out(7, 0, m).cell == 34);
    CHECK(lay_out(7, 1000, m).cell == 34);
    CHECK(lay_out(7, 7 * 34, m).cell == 34);
    CHECK(lay_out(7, 7 * 34 - 1, m).cell == 33);
    CHECK(lay_out(7, 7 * 24, m).columns == 1);
    CHECK(lay_out(7, 7 * 24 - 1, m).columns == 2);
    CHECK(lay_out(7, 7 * 24 - 1, m).rows == 4);
    for (const int percent : {100, 125, 150, 200}) {
        const Metrics s = metrics_at(percent);
        for (int count = 1; count <= 12; ++count) {
            int  columns = 1;
            bool inside = true, apart = true;
            for (int height = 1200; height >= s.cell_min; --height) {
                const Rail rail = lay_out(count, height, s);
                CHECK(rail.columns >= columns); // never fewer in a lower window
                columns = rail.columns;
                std::vector<Box> cells;
                for (int i = 0; i < count; ++i) {
                    const Box cell = TabRailLayout::cell_box(rail, i, s);
                    inside &= cell.x >= 0 && cell.y >= 0 && cell.right() <= rail.columns * s.width && cell.bottom() <= height;
                    for (const Box& other : cells)
                        apart &= !cell.meets(other);
                    cells.push_back(cell);
                }
            }
            INFO(percent << " %, " << count << " pages");
            CHECK(inside);
            CHECK(apart);
        }
    }
}

TEST_CASE("Rail layout: the number never covers the icon", "[TabRail]")
{
    for (const int percent : {100, 125, 150, 175, 200, 250, 300}) {
        const Metrics m = metrics_at(percent);
        for (int height = m.cell_min; height <= m.cell; ++height) {
            INFO(percent << " %, cell " << height);
            const Box  cell{m.width, 3 * height, m.width, height};
            const Mark mark = TabRailLayout::mark_for(5, height, m);
            CHECK(TabRailLayout::mark_for(0, height, m) == Mark::None);
            const Box icon = TabRailLayout::icon_box(cell, mark, m);
            CHECK(icon.y >= cell.y);
            CHECK(icon.bottom() <= cell.bottom());
            CHECK(icon.x > cell.x);
            for (int text = 1; text <= m.width; text += 3) {
                const Box badge = TabRailLayout::mark_box(cell, mark, text, m);
                CHECK_FALSE(badge.meets(icon));
                CHECK(badge.x >= cell.x);
                CHECK(badge.right() <= cell.right());
                CHECK(badge.y >= cell.y);
                CHECK(badge.bottom() <= cell.bottom());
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

TEST_CASE("Rail layout: where the arrow keys go", "[TabRail]")
{
    using TabRailLayout::neighbour;
    const Rail one{1, 7, 34};
    CHECK(neighbour(one, 7, 2, 0, 1) == 3);
    CHECK(neighbour(one, 7, 2, 0, -1) == 1);
    CHECK(neighbour(one, 7, 2, 1, 0) == 3);
    CHECK(neighbour(one, 7, 0, 0, -1) == 0);
    CHECK(neighbour(one, 7, 6, 0, 1) == 6);
    CHECK(neighbour(one, 7, -1, 0, 1) == -1);
    // 0 4 / 1 5 / 2 6 / 3
    const Rail two{2, 4, 24};
    CHECK(neighbour(two, 7, 3, 0, 1) == 4);
    CHECK(neighbour(two, 7, 1, 1, 0) == 5);
    CHECK(neighbour(two, 7, 5, -1, 0) == 1);
    CHECK(neighbour(two, 7, 3, 1, 0) == 6);
    CHECK(neighbour(two, 7, 5, 1, 0) == 5);
    CHECK(neighbour(two, 7, 1, -1, 0) == 1);
}

TEST_CASE("TabWrap as icons: changing the look keeps the pages, the one shown and the numbers", "[TabRail]")
{
    Fixture f;
    f.pages->SelectItem(4);
    f.pages->SetItemChanges(0, 13);
    f.pages->SetItemIcon(0, "param_layer_height");
    f.changed.clear();
    const wxSize tabs = f.pages->GetBestSize();
    f.icons(700);
    CHECK(f.pages->GetCount() == kPages.size());
    CHECK(f.pages->GetSelection() == 4);
    CHECK(f.pages->GetItemChanges(0) == 13);
    CHECK(f.pages->GetItemIcon(0) == "param_layer_height");
    CHECK(f.pages->GetColumnCount() == 1);
    CHECK(f.pages->GetSize().x == 33);
    for (wxWindow* child : f.pages->GetChildren())
        CHECK_FALSE(child->IsShown());

    f.pages->SetLook(TabWrap::Look::Tabs);
    f.pages->SetSize(420, tabs.y);
    CHECK(f.pages->GetSelection() == 4);
    CHECK(f.pages->GetBestSize() == tabs);
    CHECK(f.changed.empty()); // the page was not changed, so it is not built again
}

TEST_CASE("TabWrap as icons: clicks, keys, tooltips and the name for a screen reader", "[TabRail]")
{
    Fixture f;
    f.icons(700);
    f.mouse(wxEVT_LEFT_DOWN, f.middle(6));
    f.mouse(wxEVT_LEFT_UP, f.middle(6));
    CHECK(f.pages->GetSelection() == 6);
    f.mouse(wxEVT_LEFT_DOWN, {10, 600}); // under the icons
    f.mouse(wxEVT_LEFT_UP, {10, 600});
    CHECK(f.pages->GetSelection() == 6);
    f.key(WXK_DOWN);
    CHECK(f.pages->GetSelection() == 6);
    f.key(WXK_UP);
    CHECK(f.pages->GetSelection() == 5);
    CHECK(f.changed == std::vector<int>{6, 5});

    // An icon always has a tooltip: its name, and how much is changed.
    CHECK(f.pages->GetItemTooltip(2) == "Speed");
    f.pages->SetItemChanges(2, 3);
    CHECK(f.pages->GetItemTooltip(2) == "Speed\n3 changed");
    f.mouse(wxEVT_MOTION, f.middle(2));
    CHECK(f.pages->GetToolTipText() == "Speed\n3 changed");
    f.mouse(wxEVT_LEAVE_WINDOW, {-1, -1});
    CHECK(f.pages->GetToolTipText().empty());
#ifdef __WXMSW__
    f.pages->SelectItem(2);
    CHECK(f.pages->GetLabel() == "Speed, 3 changed");
    f.pages->SetLook(TabWrap::Look::Tabs);
    CHECK(f.pages->GetLabel().empty());
#endif
}

TEST_CASE("TabWrap as icons: every icon is in view in a low window, at every scale", "[TabRail]")
{
    for (const int dpi : {96, 120, 144, 192}) {
        Fixture f;
        f.pages->dpi = dpi;
        f.pages->Rescale();
        for (unsigned i = 0; i < kPages.size(); ++i)
            f.pages->SetItemChanges(i, i % 2 == 0 ? 5 : 128);
        for (const int height : {700, 400, 230, 160, 90, 60}) {
            const int h = height * dpi / 96;
            f.icons(h);
            INFO(dpi << " dpi, height " << h);
            const wxRect client(f.pages->GetSize());
            CHECK(f.pages->GetSize().y == h);
            for (unsigned i = 0; i < kPages.size(); ++i) {
                CHECK(client.Contains(f.pages->GetItemRect(i)));
                CHECK(f.pages->GetItemRect(i).Contains(f.pages->GetItemIconRect(i)));
                CHECK(f.pages->GetItemRect(i).Contains(f.pages->GetItemMarkRect(i)));
                CHECK_FALSE(f.pages->GetItemIconRect(i).Intersects(f.pages->GetItemMarkRect(i)));
                CHECK(f.pages->HitTest(f.middle(int(i))) == int(i));
            }
        }
        CHECK(f.pages->GetColumnCount() > 1);
        f.set_height(700 * dpi / 96);
        CHECK(f.pages->GetColumnCount() == 1);
    }
}

TEST_CASE("TabWrap as icons: a row's sizer learns the width with the height, in one pass", "[TabRail]")
{
    Fixture f;
    f.pages->SetLook(TabWrap::Look::Icons);
    f.pages->SetMinSize(wxDefaultSize);
    // As in ParamsPanel: under the tab's own rows, left of the page.
    auto* column = new wxBoxSizer(wxVERTICAL);
    auto* row    = new wxBoxSizer(wxHORIZONTAL);
    auto* strips = new wxBoxSizer(wxHORIZONTAL);
    auto* page   = new wxWindow(f.panel, wxID_ANY);
    strips->Add(f.pages, 0, wxEXPAND);
    row->Add(strips, 0, wxEXPAND);
    row->Add(page, 1, wxEXPAND);
    column->AddSpacer(100);
    column->Add(row, 1, wxEXPAND);
    int columns = 1;
    for (const int height : {700, 150, 110, 150, 700}) {
        column->SetDimension(0, 0, 400, 100 + height);
        INFO("height " << height);
        CHECK(f.pages->GetSize().y == height);
        CHECK(f.pages->GetSize().x == f.pages->GetColumnCount() * 32 + 1);
        CHECK(page->GetPosition().x == f.pages->GetSize().x);
        CHECK(page->GetSize().x == 400 - f.pages->GetSize().x);
        columns = std::max(columns, f.pages->GetColumnCount());
    }
    CHECK(columns > 1);
    CHECK(f.pages->GetColumnCount() == 1);
    delete column;
}

TEST_CASE("TabWrap as icons: the MCP tools read the same pages and numbers", "[TabRail][Mcp]")
{
    Fixture f;
    f.icons(700);
    f.pages->SelectItem(5);
    f.pages->SetItemChanges(0, 13);
    CHECK(Mcp::kind_of(f.pages) == "selector");
    CHECK(Mcp::value_of(f.pages) == "Others");
    const auto selector = Mcp::selector_choices(f.pages);
    REQUIRE(selector);
    CHECK(selector->options == kPages);
    CHECK(selector->selected == 5);
    const auto regions = f.pages->agent_regions();
    REQUIRE(regions.size() == kPages.size());
    CHECK(regions[0].label == "Quality");
    CHECK(regions[0].value == "13 changed");
    CHECK(regions[5].checked == 1);
    CHECK(f.pages->HitTest(regions[6].at) == 6);
}

TEST_CASE("TabWrap as icons: the icon asked for, in one ink on the chosen page, or a letter", "[TabRail]")
{
    for (const bool dark : {false, true}) {
        Fixture f;
        StateColor::SetDarkMode(dark);
        INFO((dark ? "dark" : "light"));
        std::vector<std::pair<std::string, bool>> asked;
        f.pages->SetIconLoader([&asked](const std::string& icon, int size, const wxColour& ink) {
            CHECK(size == 18);
            asked.emplace_back(icon, ink.IsOk());
            wxImage image(18, 18);
            image.SetRGB(wxRect(0, 0, 18, 18), 255, 0, 255);
            return wxBitmap(image);
        });
        f.pages->SetItemIcon(0, "a");
        f.pages->SetItemIcon(1, "b");
        f.pages->SelectItem(1);
        f.icons(700);
        auto count_of = [&f](const wxImage& image, const wxRect& rc, const wxColour& colour) {
            auto near_to = [](int a, int b) { return std::abs(a - b) <= 24; };
            int  n       = 0;
            for (int y = rc.y; y < rc.y + rc.height; ++y)
                for (int x = rc.x; x < rc.x + rc.width; ++x)
                    n += near_to(image.GetRed(x, y), colour.Red()) && near_to(image.GetGreen(x, y), colour.Green()) && near_to(image.GetBlue(x, y), colour.Blue());
            return n;
        };
        const wxColour magenta(255, 0, 255), accent = StateColor::darkModeColorFor(wxColour("#009688")), ground = StateColor::darkModeColorFor(*wxWHITE);
        wxImage        image = f.pages->painted();
        CHECK(asked == std::vector<std::pair<std::string, bool>>{{"a", false}, {"b", true}});
        CHECK(count_of(image, f.pages->GetItemIconRect(0), magenta) == 18 * 18);
        CHECK(count_of(image, f.pages->GetItemRect(1), accent) > 300);
        // The third page has no icon: a letter.
        CHECK(count_of(image, f.pages->GetItemIconRect(2), ground) < 18 * 18);
        CHECK(count_of(image, f.pages->GetItemIconRect(2), magenta) == 0);

        f.pages->SetChangesColour(wxColour(0, 255, 0));
        f.pages->SetItemChanges(0, 13);
        image = f.pages->painted();
        CHECK(count_of(image, f.pages->GetItemMarkRect(0), wxColour(0, 255, 0)) > 20);
        CHECK(count_of(image, f.pages->GetItemIconRect(0), magenta) == 18 * 18); // all of the icon is still seen
        CHECK(asked.size() == 2);                                               // and it is not made again
    }
}

// Pictures for a person to look at: run it by name with EDGE_TAB_SHOTS set to a folder.
TEST_CASE("TabWrap as icons: pictures", "[.][TabRailShots]")
{
    const char* dir = std::getenv("EDGE_TAB_SHOTS");
    if (dir == nullptr)
        return;
    const std::string resources = Slic3r::resources_dir();
    Slic3r::set_resources_dir(SLIC3R_TEST_RESOURCES_DIR);
    Slic3r::set_var_dir(std::string(SLIC3R_TEST_RESOURCES_DIR) + "/images");
    for (const bool dark : {true, false})
        for (const int dpi : {96, 120, 144, 192})
            for (const int height : {420, 190, 100}) {
                Fixture f;
                wxInitAllImageHandlers();
                StateColor::SetDarkMode(dark);
                f.pages->dpi = dpi;
                f.pages->SetFont(wxFont(11, wxFONTFAMILY_SWISS, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL, false, "HarmonyOS Sans SC"));
                f.pages->Rescale();
                BitmapCache cache;
                f.pages->SetIconLoader([&cache, dark, dpi](const std::string& icon, int size, const wxColour& ink) {
                    const wxBitmap* loaded = cache.load_svg(icon, 0, unsigned(size * dpi / 96), false, dark);
                    if (loaded == nullptr)
                        return wxBitmap();
                    wxImage image = loaded->ConvertToImage();
                    if (ink.IsOk())
                        image.SetRGB(wxRect(image.GetSize()), ink.Red(), ink.Green(), ink.Blue());
                    return wxBitmap(image);
                });
                const int counts[] = {13, 0, 2, 3, 0, 128, 0};
                for (unsigned i = 0; i < 7; ++i) {
                    f.pages->SetItemIcon(i, settings_page_icon(kPages[i], "custom-gcode_" + std::string(i == 2 ? "speed" : i == 3 ? "support" : "other")));
                    f.pages->SetItemChanges(i, counts[i]);
                }
                f.pages->AppendItem("Plug-in");
                f.pages->SelectItem(3);
                f.icons(height * dpi / 96);
                f.mouse(wxEVT_MOTION, f.middle(1));
                f.pages->painted().SaveFile(wxString::Format("%s/icons_%d_%dpct_%s.png", wxString::FromUTF8(dir), height, dpi * 100 / 96, dark ? "dark" : "light"),
                                            wxBITMAP_TYPE_PNG);
            }
    Slic3r::set_resources_dir(resources);
}
