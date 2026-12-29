#include <catch2/catch.hpp>

// The sidebar's settings pages as tabs on several rows (Widgets/TabWrap): the row layout, the count of changed
// settings, and a TabCtrl's items, selection and events in it, as the MCP tools read them too.

#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Widgets/StateColor.hpp"
#include "slic3r/GUI/Widgets/TabWrap.hpp"

#include <wx/app.h>
#include <wx/dcmemory.h>
#include <wx/frame.h>
#include <wx/image.h>
#include <wx/init.h>
#include <wx/sizer.h>

#include <clocale>
#include <cstdlib>
#include <string>
#include <vector>

using namespace Slic3r::GUI;
using TabWrapLayout::Place;

namespace {

// Starting wx may change the process locale; the cases that run after these see the one they found.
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

// The control on a display of any scale, and painted into a bitmap.
class ProbeTabs : public TabWrap
{
public:
    int dpi = 96;

    ProbeTabs(wxWindow* parent, const wxSize& size) : TabWrap(parent, wxID_ANY, wxDefaultPosition, size, wxBORDER_NONE) {}
    wxSize GetDPI() const override { return {dpi, dpi}; }
    void   selected_look(const StateColor& border, const StateColor& background)
    {
        m_selected_border     = border;
        m_selected_background = background;
    }
    // The number's height for a hundred of the name's.
    int count_height()
    {
        int name = 0, count = 0;
        GetTextExtent("8", nullptr, &name, nullptr, nullptr, &m_font);
        GetTextExtent("8", nullptr, &count, nullptr, nullptr, &m_count_font);
        return count * 100 / std::max(name, 1);
    }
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

// A plain wxApp, not GUI_App.
struct Fixture
{
    LocaleGuard      locale_guard;
    wxFrame*         frame = nullptr;
    wxWindow*        panel = nullptr;
    ProbeTabs*       pages = nullptr;
    std::vector<int> changed;

    explicit Fixture(int width = 420)
    {
        if (wxApp::GetInstance() == nullptr) {
            wxApp::SetInstance(new wxApp());
            static wxChar  arg0[] = wxT("slic3rutils_tests");
            static wxChar* argv[] = {arg0, nullptr};
            static int     argc   = 1;
            REQUIRE(wxEntryStart(argc, argv));
        }
        // Never shown.
        frame = new wxFrame(nullptr, wxID_ANY, "pages", wxDefaultPosition, wxSize(1000, 600));
        panel = new wxWindow(frame, wxID_ANY, wxDefaultPosition, wxSize(width, 500));
        pages = new ProbeTabs(panel, wxSize(width, 40));
        pages->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& e) { changed.push_back(e.GetInt()); });
    }
    ~Fixture()
    {
        StateColor::SetDarkMode(false);
        frame->Destroy();
    }

    void add(const std::vector<std::string>& names)
    {
        for (const std::string& name : names)
            pages->AppendItem(wxString::FromUTF8(name.c_str()));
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
    void set_width(int width)
    {
        pages->SetSize(width, pages->GetBestSize().y);
        pages->SetSize(width, pages->GetBestSize().y);
    }
};

const std::vector<std::string> kPages{"Quality", "Strength", "Speed", "Support", "Multimaterial", "Others", "Filament"};

std::vector<int> rows_of(const std::vector<Place>& places)
{
    std::vector<int> out;
    for (const Place& p : places)
        out.push_back(p.row);
    return out;
}

// In order, in the room, every row filled from end to end, `gap` between two tabs.
void check_filled(const std::vector<Place>& places, int room, int gap)
{
    for (size_t i = 0; i < places.size(); ++i) {
        const bool first = i == 0 || places[i].row != places[i - 1].row;
        const bool last  = i + 1 == places.size() || places[i + 1].row != places[i].row;
        CHECK(places[i].width > 0);
        CHECK(places[i].x == (first ? 0 : places[i - 1].x + places[i - 1].width + gap));
        if (first)
            CHECK(places[i].row == (i == 0 ? 0 : places[i - 1].row + 1));
        if (last)
            CHECK(places[i].x + places[i].width == room);
    }
}

} // namespace

TEST_CASE("TabWrap layout: as few rows as hold the tabs, evenly shared", "[TabWrap]")
{
    using TabWrapLayout::lay_out;
    CHECK(lay_out({}, 300, 2).empty());

    // One row while it fits, to the pixel.
    CHECK(rows_of(lay_out({100, 100, 96}, 300, 2)) == std::vector<int>{0, 0, 0});
    CHECK(rows_of(lay_out({100, 100, 97}, 300, 2)) == std::vector<int>{0, 1, 1});
    // The seven pages of the process: four and three, not six and one.
    const std::vector<int> process{84, 94, 70, 80, 122, 70, 80};
    CHECK(rows_of(lay_out(process, 390, 2)) == std::vector<int>{0, 0, 0, 0, 1, 1, 1});
    CHECK(rows_of(lay_out({60, 60, 60, 60, 60, 60}, 330, 2)) == std::vector<int>{0, 0, 0, 1, 1, 1});
    // Narrower: more rows, never fewer.
    int rows = 1;
    for (int room = 700; room >= 1; --room) {
        const auto places = lay_out(process, room, 2);
        CHECK(TabWrapLayout::row_count(places) >= rows);
        rows = TabWrapLayout::row_count(places);
        check_filled(places, room, 2);
    }
    CHECK(rows == 7);
}

TEST_CASE("TabWrap layout: a tab wider than the room takes a row of its own", "[TabWrap]")
{
    const auto places = TabWrapLayout::lay_out({40, 40, 500, 40, 40}, 200, 4);
    CHECK(rows_of(places) == std::vector<int>{0, 0, 1, 2, 2});
    CHECK(places[2].width == 200);
    check_filled(places, 200, 4);
    check_filled(TabWrapLayout::lay_out({50, 50}, 0, 4), 1, 4); // no room yet
}

TEST_CASE("TabWrap layout: where the arrow keys go", "[TabWrap]")
{
    using TabWrapLayout::neighbour;
    // 0 1 2 3 / 4 5 6
    const std::vector<Place> two{{0, 0, 100}, {0, 100, 100}, {0, 200, 100}, {0, 300, 100}, {1, 0, 200}, {1, 200, 100}, {1, 300, 100}};
    CHECK(neighbour(two, 3, 1, 0) == 4); // on to the next row
    CHECK(neighbour(two, 4, -1, 0) == 3);
    CHECK(neighbour(two, 0, -1, 0) == 0);
    CHECK(neighbour(two, 6, 1, 0) == 6);
    CHECK(neighbour(two, 1, 0, 1) == 4);
    CHECK(neighbour(two, 3, 0, 1) == 6);
    CHECK(neighbour(two, 5, 0, -1) == 2);
    CHECK(neighbour(two, 0, 0, -1) == 0);
    CHECK(neighbour(two, 5, 0, 1) == 5);
    // One row: as left and right.
    const std::vector<Place> one{{0, 0, 100}, {0, 100, 100}};
    CHECK(neighbour(one, 0, 0, 1) == 1);
    CHECK(neighbour(one, 1, 0, -1) == 0);
    CHECK(neighbour(one, -1, 1, 0) == -1);
}

TEST_CASE("TabWrap: every changed setting of a page counts once", "[TabWrap]")
{
    using TabWrapLayout::count_changes;
    constexpr int system = 1, saved = 2;
    const std::map<std::string, int> flags{{"layer_height", system | saved}, {"wall_loops", system}, {"seam_position", 0}, {"brim_width", saved},
                                           {"nozzle_diameter#0", 0},         {"nozzle_diameter#1", 0}, {"outer_wall_speed", 0}, {"outer_wall_speed#0", 0}};
    // A preset: those that differ from the saved one, the system's value or not.
    CHECK(count_changes({"layer_height", "wall_loops", "seam_position", "brim_width"}, flags, saved) == 2);
    // An object: its own values.
    CHECK(count_changes({"layer_height", "wall_loops", "seam_position", "brim_width"}, flags, system) == 2);
    CHECK(count_changes({"layer_height", "brim_width"}, flags, system) == 1);
    // What only its plate sets is flagged on an object too, and is not its own.
    const std::vector<std::string> own{"seam_position", "outer_wall_speed", "layer_height"};
    CHECK(count_changes({"seam_position", "nozzle_diameter#0", "outer_wall_speed#0", "layer_height"}, flags, system, &own) == 2);
    // On two rows, or with a value per nozzle: one setting.
    CHECK(count_changes({"seam_position", "seam_position"}, flags, saved) == 1);
    CHECK(count_changes({"nozzle_diameter#0", "nozzle_diameter#1", "outer_wall_speed", "outer_wall_speed#0"}, flags, saved) == 2);
    CHECK(count_changes({"unknown"}, flags, saved) == 0);
    CHECK(count_changes({}, flags, saved) == 0);
}

TEST_CASE("TabWrap: the items, the selection and the events of a TabCtrl", "[TabWrap]")
{
    Fixture f;
    f.add(kPages);
    REQUIRE(f.pages->GetCount() == kPages.size());
    f.pages->SelectItem(2);
    CHECK(f.changed == std::vector<int>{2});
    for (wxWindow* child : f.pages->GetChildren())
        CHECK_FALSE(child->IsShown());

    // The number is no part of the name.
    f.pages->SetItemChanges(0, 13);
    CHECK(f.pages->GetItemText(0) == "Quality");
    CHECK(f.pages->GetItemChanges(0) == 13);

    // A click: pressed and released on one tab.
    f.mouse(wxEVT_LEFT_DOWN, f.middle(6));
    f.mouse(wxEVT_LEFT_UP, f.middle(6));
    CHECK(f.pages->GetSelection() == 6);
    f.mouse(wxEVT_LEFT_DOWN, f.middle(1));
    f.mouse(wxEVT_LEFT_UP, f.middle(3));
    CHECK(f.pages->GetSelection() == 6);
    f.mouse(wxEVT_LEFT_DOWN, {1, 1});
    f.mouse(wxEVT_LEFT_UP, {1, 1});
    CHECK(f.pages->GetSelection() == 6);
    CHECK(f.changed == std::vector<int>{2, 6});

    f.key(WXK_RIGHT);
    CHECK(f.pages->GetSelection() == 6);
    f.key(WXK_LEFT);
    CHECK(f.pages->GetSelection() == 5);
    f.key(WXK_UP);
    CHECK(f.pages->GetItemRect(f.pages->GetSelection()).y < f.pages->GetItemRect(5).y);

    // Pages go and come: the numbers stay with their pages.
    f.pages->SetItemChanges(4, 1);
    CHECK(f.pages->DeleteItem(1));
    CHECK(f.pages->GetItemText(3) == "Multimaterial");
    CHECK(f.pages->GetItemChanges(3) == 1);
    CHECK(f.pages->GetItemChanges(4) == 0);
    f.pages->DeleteAllItems();
    CHECK(f.pages->GetCount() == 0);
    CHECK(f.pages->GetSelection() == -1);
    CHECK(f.pages->HitTest({20, 20}) == -1);
    f.pages->SetSize(200, 40);
    CHECK(f.pages->painted().IsOk());
}

TEST_CASE("TabWrap: the height follows the rows, at every scale", "[TabWrap]")
{
    for (const int dpi : {96, 120, 144, 168, 192}) {
        Fixture f;
        f.pages->dpi = dpi;
        f.pages->SetFont(wxFont(11, wxFONTFAMILY_SWISS, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL));
        f.pages->Rescale();
        // Whatever the main display's scale is.
        CHECK(f.pages->count_height() >= 80);
        CHECK(f.pages->count_height() < 100);
        f.add(kPages);
        f.pages->SelectItem(0);
        const int scale = dpi * 100 / 96;
        int       rows = 0, height = 0;
        for (int width = 900 * scale / 100; width >= 120 * scale / 100; width -= 7) {
            f.set_width(width);
            CHECK(f.pages->GetRowCount() >= rows);
            if (f.pages->GetRowCount() == rows)
                CHECK(f.pages->GetBestSize().y == height);
            else
                CHECK(f.pages->GetBestSize().y > height);
            rows   = f.pages->GetRowCount();
            height = f.pages->GetBestSize().y;
            const wxRect last = f.pages->GetItemRect(unsigned(kPages.size() - 1));
            CHECK(last.GetBottom() < height);
            CHECK(last.GetRight() < width);
        }
        CHECK(rows > 1);
    }
}

TEST_CASE("TabWrap: a sizer learns the height with the width, in one pass", "[TabWrap]")
{
    Fixture f;
    f.add(kPages);
    // As in the sidebar: the tab's own panel in a column over the page.
    auto* column = new wxBoxSizer(wxVERTICAL);
    auto* inner  = new wxBoxSizer(wxVERTICAL);
    auto* page   = new wxWindow(f.frame, wxID_ANY);
    inner->Add(f.pages, 1, wxEXPAND);
    f.panel->SetSizer(inner);
    f.panel->SetMinSize(wxDefaultSize); // wx makes the size a window is created with its least one
    column->Add(f.panel, 0, wxEXPAND);
    column->Add(page, 1, wxEXPAND);
    f.pages->SetMinSize(wxSize(200, -1));
    for (const int width : {900, 420, 300, 210, 300, 420, 900}) {
        column->SetDimension(0, 0, width, 700); // a sizer's whole Layout(), once
        f.panel->Layout();
        CHECK(f.pages->GetSize().x == width);
        CHECK(f.pages->GetSize().y == f.pages->GetBestSize().y);
        CHECK(page->GetPosition().y == f.pages->GetSize().y);
        CHECK(f.pages->GetItemRect(6).GetBottom() < f.pages->GetSize().y);
    }
    CHECK(f.pages->GetRowCount() == 1);
    delete column;
}

TEST_CASE("TabWrap: selecting a page moves no tab", "[TabWrap]")
{
    Fixture f(330);
    f.add(kPages);
    f.pages->SetItemChanges(0, 13);
    f.pages->SelectItem(0);
    std::vector<wxRect> before;
    for (unsigned i = 0; i < kPages.size(); ++i)
        before.push_back(f.pages->GetItemRect(i));
    for (unsigned item = 1; item < kPages.size(); ++item) {
        f.pages->SelectItem(int(item));
        for (unsigned i = 0; i < kPages.size(); ++i)
            CHECK(f.pages->GetItemRect(i) == before[i]);
    }
}

TEST_CASE("TabWrap: one page is one full tab, and the tooltip tells what does not fit", "[TabWrap]")
{
    Fixture f;
    f.add({"Plate Settings"});
    CHECK(f.pages->GetRowCount() == 1);
    CHECK(f.pages->GetItemRect(0).width > 350);
    CHECK_FALSE(f.pages->IsItemCut(0));
    CHECK(f.pages->GetItemTooltip(0).empty());

    f.pages->SetChangesTooltip([](int count) { return wxString::Format("%d changed", count); });
    f.pages->SetItemChanges(0, 2);
    CHECK(f.pages->GetItemTooltip(0) == "2 changed");
    f.pages->SetItemText(0, "A page with a name that is a good deal longer than any sidebar is wide, in any language");
    CHECK(f.pages->IsItemCut(0));
    CHECK(f.pages->GetItemTooltip(0) == f.pages->GetItemText(0) + "\n2 changed");
    // It follows the pointer.
    f.mouse(wxEVT_MOTION, f.middle(0));
    CHECK(f.pages->GetToolTipText() == f.pages->GetItemTooltip(0));
    f.pages->SetItemText(0, "Plate");
    f.pages->SetItemChanges(0, 0);
    CHECK(f.pages->GetToolTipText().empty());
}

TEST_CASE("TabWrap: painted with the number and the selected tab in the changed colour", "[TabWrap]")
{
    const wxColour orange("#F1754E");
    for (const bool dark : {false, true}) {
        Fixture f;
        StateColor::SetDarkMode(dark);
        f.add(kPages);
        f.pages->SelectItem(3);
        f.set_width(420);
        // A display's colour profile and smoothed edges move a colour a little.
        auto near_to  = [](int a, int b) { return std::abs(a - b) <= 24; };
        auto count_of = [&f, near_to](const wxImage& image, int item, const wxColour& colour) {
            const wxRect rc = f.pages->GetItemRect(unsigned(item));
            int          n  = 0;
            for (int y = rc.y; y < rc.y + rc.height; ++y)
                for (int x = rc.x; x < rc.x + rc.width; ++x)
                    n += near_to(image.GetRed(x, y), colour.Red()) && near_to(image.GetGreen(x, y), colour.Green()) && near_to(image.GetBlue(x, y), colour.Blue());
            return n;
        };
        const wxImage plain = f.pages->painted();
        CHECK(count_of(plain, 0, orange) == 0);
        CHECK(count_of(plain, 3, orange) > 20); // its border
        CHECK(count_of(plain, 3, StateColor::darkModeColorFor(wxColour("#FFF3EB"))) > 200);
        f.pages->SetChangesColour(wxColour(255, 0, 255));
        f.pages->SetItemChanges(0, 13);
        CHECK(count_of(f.pages->painted(), 0, wxColour(255, 0, 255)) > 0);
    }
}

TEST_CASE("TabWrap: the MCP tools read the pages, the page shown and the numbers", "[TabWrap][Mcp]")
{
    Fixture f;
    f.add(kPages);
    f.pages->SelectItem(5);
    CHECK(Mcp::kind_of(f.pages) == "selector");
    CHECK(Mcp::value_of(f.pages) == "Others");
    auto selector = Mcp::selector_choices(f.pages);
    REQUIRE(selector);
    CHECK(selector->options == kPages);
    CHECK(selector->selected == 5);
    CHECK(Mcp::selector_note(*selector) == "options: Quality | Strength | Speed | Support | Multimaterial | Others | Filament");

    f.pages->SetItemChanges(0, 13);
    f.pages->SetItemChanges(4, 1);
    selector = Mcp::selector_choices(f.pages);
    REQUIRE(selector);
    CHECK(selector->options == kPages);
    CHECK(Mcp::selector_note(*selector) ==
          "options: Quality | Strength | Speed | Support | Multimaterial | Others | Filament; changed settings: Quality 13 | Multimaterial 1");

    const auto regions = f.pages->agent_regions();
    REQUIRE(regions.size() == kPages.size());
    CHECK(regions[0].label == "Quality");
    CHECK(regions[0].value == "13 changed");
    CHECK(regions[1].value.empty());
    CHECK(regions[5].checked == 1);
    CHECK(f.pages->HitTest(regions[6].at) == 6);

    // The plain strip of a settings window reads as before.
    auto* strip = new TabCtrl(f.panel, wxID_ANY, wxDefaultPosition, wxSize(390, 40), wxBORDER_NONE);
    strip->AppendItem("Cooling");
    strip->SetItemChanges(0, 3);
    selector = Mcp::selector_choices(strip);
    REQUIRE(selector);
    CHECK(Mcp::selector_note(*selector) == "options: Cooling");
}

TEST_CASE("TabWrap: the plain strip of a settings window keeps every tab in the normal font and width", "[TabWrap]")
{
    Fixture f;
    auto*   strip = new TabCtrl(f.panel, wxID_ANY, wxDefaultPosition, wxSize(600, 40), wxBORDER_NONE);
    strip->SetFont(wxFont(11, wxFONTFAMILY_SWISS, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL));
    for (const char* name : {"Filament", "Cooling", "Advanced"})
        strip->AppendItem(name);
    std::vector<int> widths;
    for (wxWindow* button : strip->GetChildren())
        widths.push_back(button->GetMinSize().x);
    for (int item = 0; item < 3; ++item) {
        strip->SelectItem(item);
        size_t i = 0;
        for (wxWindow* button : strip->GetChildren()) {
            CHECK(button->GetFont().GetWeight() == wxFONTWEIGHT_NORMAL);
            CHECK(button->GetMinSize().x == widths[i++]);
        }
    }
}

// Pictures for a person to look at: run it by name with EDGE_TAB_SHOTS set to a folder.
TEST_CASE("TabWrap: pictures", "[.][TabWrapShots]")
{
    const char* dir = std::getenv("EDGE_TAB_SHOTS");
    if (dir == nullptr)
        return;
    const std::vector<std::string> german{"Qualität", "Stärke", "Geschwindigkeit", "Stützen", "Multimaterial", "Sonstiges", "Filament"};
    const std::vector<std::string> russian{"Качество", "Сила", "Скорость", "Поддержка", "Экструдер ММ", "Прочее", "Профиль прутка"};
    struct Shot { const char* name; const std::vector<std::string>* names; int width; int dpi; };
    for (const bool dark : {true, false})
        for (const bool app_accent : {false, true})
            for (const Shot& shot : {Shot{"en_420", &kPages, 420, 96}, Shot{"en_700", &kPages, 700, 96}, Shot{"de_420", &german, 420, 96},
                                     Shot{"ru_420", &russian, 420, 96}, Shot{"ru_300", &russian, 300, 96}, Shot{"en_200pct", &kPages, 840, 192}}) {
                Fixture f;
                wxInitAllImageHandlers();
                StateColor::SetDarkMode(dark);
                f.pages->dpi = shot.dpi;
                f.pages->SetFont(wxFont(11, wxFONTFAMILY_SWISS, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL, false, "HarmonyOS Sans SC"));
                if (app_accent)
                    f.pages->selected_look(StateColor(wxColour("#009688")), StateColor(wxColour("#E5F0EE")));
                f.add(*shot.names);
                const int counts[] = {13, 10, 2, 3, 1, 3, 0};
                for (unsigned i = 0; i < 7; ++i)
                    f.pages->SetItemChanges(i, counts[i]);
                f.pages->SelectItem(3);
                f.set_width(shot.width);
                f.pages->painted().SaveFile(wxString::FromUTF8(dir) + "/tabs_" + shot.name + (dark ? "_dark" : "_light") + (app_accent ? "_teal" : "_orange") + ".png",
                                            wxBITMAP_TYPE_PNG);
            }
}
