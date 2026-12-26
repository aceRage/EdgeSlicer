#include <catch2/catch.hpp>

// The sidebar's settings pages in a drop-down list (Widgets/TabDropDown): it mirrors a TabCtrl's items and
// selection, sends the TabCtrl's events, and the MCP tools read the pages from it open or closed.

#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Widgets/ComboBox.hpp"
#include "slic3r/GUI/Widgets/TabDropDown.hpp"

#include <wx/app.h>
#include <wx/frame.h>
#include <wx/init.h>

#include <clocale>
#include <string>
#include <vector>

using namespace Slic3r::GUI;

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

// Never shown. A plain wxApp, not GUI_App, so the list is built without its icons: loading one asks the app
// for the dark mode.
struct Fixture
{
    LocaleGuard      locale_guard;
    wxFrame*         frame = nullptr;
    TabDropDown*     pages = nullptr;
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
        frame = new wxFrame(nullptr, wxID_ANY, "pages", wxDefaultPosition, wxSize(400, 300));
        pages = new TabDropDown(frame, wxID_ANY, wxDefaultPosition, wxSize(390, 40), wxBORDER_NONE, wxCB_READONLY | CB_NO_DROP_ICON);
        pages->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& e) { changed.push_back(e.GetInt()); });
    }
    ~Fixture() { frame->Destroy(); }

    void add(const std::vector<std::string>& names)
    {
        for (const std::string& name : names)
            pages->AppendItem(name);
    }
    void key(int code)
    {
        wxKeyEvent e(wxEVT_KEY_DOWN);
        e.m_keyCode = code;
        e.SetEventObject(pages->GetComboBox());
        pages->GetComboBox()->GetEventHandler()->ProcessEvent(e);
    }
};

const std::vector<std::string> kPages{"Quality", "Strength", "Speed", "Support", "Multimaterial", "Others", "Filament"};

} // namespace

TEST_CASE("TabDropDown: one page looks like the tab strip, two and more like a list", "[TabDropDown]")
{
    Fixture   f;
    ComboBox* combo = f.pages->GetComboBox();
    CHECK_FALSE(f.pages->IsDropDown());
    f.add({"Plate"});
    f.pages->SelectItem(0);
    CHECK_FALSE(f.pages->IsDropDown());
    CHECK_FALSE(combo->IsShown());
    // As tall as the plain strip: the hidden list leaves no space.
    auto* strip = new TabCtrl(f.frame, wxID_ANY, wxDefaultPosition, wxSize(390, 40), wxBORDER_NONE);
    strip->AppendItem("Plate");
    CHECK(f.pages->GetSizer()->GetMinSize().y == strip->GetSizer()->GetMinSize().y);

    f.add({"Others"});
    CHECK(f.pages->IsDropDown());
    CHECK(combo->IsShown());
    for (wxWindow* child : f.pages->GetChildren())
        CHECK(child->IsShown() == (child == combo));

    CHECK(f.pages->DeleteItem(1));
    CHECK_FALSE(f.pages->IsDropDown());
    CHECK_FALSE(combo->IsShown());
    CHECK(f.pages->GetSelection() == 0);
}

TEST_CASE("TabDropDown: the list holds every page and picks as a tab does", "[TabDropDown]")
{
    Fixture f;
    f.add(kPages);
    ComboBox* combo = f.pages->GetComboBox();
    REQUIRE(combo->GetCount() == kPages.size());
    for (unsigned i = 0; i < kPages.size(); ++i)
        CHECK(combo->GetString(i) == kPages[i]);

    f.pages->SelectItem(2);
    CHECK(combo->GetSelection() == 2);
    CHECK(combo->GetLabel() == "Speed");
    CHECK(f.changed == std::vector<int>{2});

    // A click on a row: the event starts at the list.
    wxCommandEvent pick(wxEVT_COMBOBOX);
    pick.SetInt(6);
    combo->GetDropDown().GetEventHandler()->ProcessEvent(pick);
    CHECK(f.pages->GetSelection() == 6);
    CHECK(combo->GetLabel() == "Filament");
    CHECK(f.changed == std::vector<int>{2, 6});

    // The page shown again is no change.
    combo->GetDropDown().GetEventHandler()->ProcessEvent(pick);
    CHECK(f.changed.size() == 2);

    // Nothing selected, as while the page list is rebuilt: the closed list shows no page.
    f.pages->Unselect();
    CHECK(combo->GetSelection() == -1);
    CHECK(combo->GetLabel().empty());

    f.pages->SelectItem(1);
    f.pages->SetItemText(1, "Walls");
    CHECK(combo->GetString(1) == "Walls");
    CHECK(combo->GetLabel() == "Walls");

    f.pages->DeleteAllItems();
    CHECK(combo->GetCount() == 0);
    CHECK_FALSE(f.pages->IsDropDown());
}

TEST_CASE("TabDropDown: the arrow keys step through the pages, the wheel does not", "[TabDropDown]")
{
    Fixture f;
    f.add(kPages);
    f.pages->SelectItem(0);
    f.key(WXK_UP);
    CHECK(f.pages->GetSelection() == 0);
    f.key(WXK_DOWN);
    f.key(WXK_RIGHT);
    CHECK(f.pages->GetSelection() == 2);
    f.key(WXK_LEFT);
    f.key(WXK_UP);
    CHECK(f.pages->GetSelection() == 0);
    f.pages->SelectItem(6);
    f.key(WXK_DOWN);
    CHECK(f.pages->GetSelection() == 6);

    f.pages->SelectItem(3);
    wxMouseEvent wheel(wxEVT_MOUSEWHEEL);
    wheel.m_wheelRotation = -120;
    wheel.m_wheelDelta    = 120;
    f.pages->GetComboBox()->GetEventHandler()->ProcessEvent(wheel);
    CHECK(f.pages->GetSelection() == 3);
}

TEST_CASE("TabDropDown: a modified page keeps its colour in the list", "[TabDropDown]")
{
    Fixture f;
    f.add(kPages);
    const wxColour modified("#F1754E"), system("#363636");
    for (unsigned i = 0; i < kPages.size(); ++i)
        f.pages->SetItemTextColour(i, StateColor(std::make_pair(0x6B6B6C, (int) StateColor::NotChecked),
                                                 std::make_pair(system, (int) StateColor::Normal)));
    f.pages->SetItemTextColour(4, modified);
    ComboBox* combo = f.pages->GetComboBox();
    CHECK(combo->GetItemTextColour(4) == modified);
    CHECK(combo->GetItemTextColour(0) == system); // not the strip's grey of an unselected tab
    // Pages hidden and shown again (a view mode) keep colour and row together.
    CHECK(f.pages->DeleteItem(0));
    CHECK(combo->GetItemTextColour(3) == modified);
    CHECK(combo->GetString(3) == "Multimaterial");
}

TEST_CASE("TabDropDown: the MCP tools read the page list from the closed list", "[TabDropDown][Mcp]")
{
    Fixture f;
    f.add(kPages);
    f.pages->SelectItem(5);
    CHECK(Mcp::kind_of(f.pages) == "selector");
    const auto selector = Mcp::selector_choices(f.pages);
    REQUIRE(selector);
    CHECK(selector->options == kPages);
    CHECK(selector->selected == 5);
    CHECK(Mcp::value_of(f.pages) == "Others");

    CHECK(Mcp::kind_of(f.pages->GetComboBox()) == "combo");
    const auto rows = Mcp::choices_of(f.pages->GetComboBox());
    REQUIRE(rows);
    CHECK(rows->labels == kPages);
    CHECK(rows->selected == 5);
}
