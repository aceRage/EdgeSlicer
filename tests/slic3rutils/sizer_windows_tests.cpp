#include <catch2/catch.hpp>

#include "plain_wx_app.hpp"

// The height range panel (ObjectLayers) is a grid of rows: title, Min Z, "-", Max Z and a cell with the row's buttons.
// Its theme change took the first item of every sizer in the grid; with one range selected the last cell is an empty
// sizer, and the app crashed. In the list of ranges it looked for the buttons one sizer too high and never found them.
// Windows only: the other platforms' CI runs have no display to create windows on.
#ifdef _WIN32

#include "slic3r/GUI/Widgets/SizerWindows.hpp"

#include <wx/frame.h>
#include <wx/sizer.h>
#include <wx/window.h>

#include <vector>

using Slic3r::GUI::for_each_sizer_window;

namespace {

// Laid out as ObjectLayers::create_layer() and create_layers_list() do.
struct Rows
{
    wxFrame*               frame{ new wxFrame(nullptr, wxID_ANY, "t") };
    wxFlexGridSizer*       grid{ new wxFlexGridSizer(5, 2, 10) };
    std::vector<wxWindow*> windows; // in layout order

    Rows() { frame->SetSizer(grid); }
    ~Rows() { frame->Destroy(); }

    wxWindow* window()
    {
        windows.push_back(new wxWindow(frame, wxID_ANY));
        return windows.back();
    }

    void add(bool with_buttons)
    {
        auto* title = new wxBoxSizer(wxHORIZONTAL);
        title->Add(window()); // icon
        title->Add(window()); // "Range"
        grid->Add(title);
        grid->Add(window()); // Min Z
        grid->Add(window()); // "-"
        grid->Add(window()); // Max Z
        auto* last = new wxBoxSizer(wxHORIZONTAL);
        grid->Add(last);
        if (with_buttons) {
            auto* buttons = new wxBoxSizer(wxHORIZONTAL);
            buttons->Add(window());
            buttons->AddSpacer(15);
            buttons->Add(window());
            last->Add(buttons);
        }
    }

    std::vector<wxWindow*> visited() const
    {
        std::vector<wxWindow*> out;
        for_each_sizer_window(grid, [&out](wxWindow* w) { out.push_back(w); });
        return out;
    }
};

} // namespace

TEST_CASE("A height range row without buttons ends in an empty sizer", "[SizerWindows]")
{
    PlainWxApp wx_app;
    Rows       rows;
    rows.add(false);
    REQUIRE(rows.windows.size() == 5);
    CHECK(rows.visited() == rows.windows);
}

TEST_CASE("The buttons of every height range row are reached", "[SizerWindows]")
{
    PlainWxApp wx_app;
    Rows       rows;
    rows.add(true);
    rows.add(true);
    REQUIRE(rows.windows.size() == 14);
    CHECK(rows.visited() == rows.windows);
}

TEST_CASE("No sizer, a cleared grid and a deleted window have nothing to visit", "[SizerWindows]")
{
    PlainWxApp wx_app;
    int        calls = 0;
    for_each_sizer_window(nullptr, [&calls](wxWindow*) { ++calls; });
    CHECK(calls == 0);

    Rows rows;
    rows.add(true);
    rows.windows.back()->Destroy(); // takes itself out of its sizer
    rows.windows.pop_back();
    CHECK(rows.visited() == rows.windows);
    rows.grid->Clear(true);
    CHECK(rows.visited().empty());
}

#endif // _WIN32
