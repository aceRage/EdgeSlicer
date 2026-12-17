#include <catch2/catch.hpp>

// Ported from OrcaSlicer #18008. Windows only: the group-box painting over its child controls is an
// MSW artefact (LabeledStaticBox::PickDC replaces wxStaticBox::OnPaint there).
#ifdef _WIN32 // not __WXMSW__: no wx header is included yet, so that would compile the test out
#include "slic3r/GUI/Widgets/LabeledStaticBox.hpp"

#include <wx/app.h>
#include <wx/dc.h>
#include <wx/dcclient.h>
#include <wx/defs.h>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/init.h>
#include <wx/msw/wrapwin.h>
#include <wx/region.h>
#include <wx/window.h>

#include <chrono>

namespace {

// A plain wxApp, not GUI_App: only window creation is needed, not the slicer.
void ensure_wx_gui()
{
    static bool started = false;
    // Another test file may have started the app already (theme_live_tests.cpp).
    if (started || wxApp::GetInstance() != nullptr)
        return;
    started = true;
    wxApp::SetInstance(new wxApp());
    static wxChar  arg0[] = wxT("slic3rutils_tests");
    static wxChar *argv[] = {arg0, nullptr};
    static int     argc   = 1;
    REQUIRE(wxEntryStart(argc, argv));
}

// A process running as a service (the self-hosted release runner) sits on a window station that is
// not visible: windows are created but never get a WM_PAINT, so the paint DC can't be inspected.
bool window_station_is_visible()
{
    USEROBJECTFLAGS flags{};
    if (!::GetUserObjectInformationW(::GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), nullptr))
        return true; // unknown: run the test
    return (flags.dwFlags & WSF_VISIBLE) != 0;
}

} // namespace

TEST_CASE("Group-box repainting preserves visible controls and repaints hidden-control space", "[LabeledStaticBox]")
{
    if (!window_station_is_visible()) {
        WARN("No visible window station (running as a service): windows never paint here, test skipped");
        return;
    }
    ensure_wx_gui();

    wxDialog dialog(nullptr, wxID_ANY, "Group-box painting", wxPoint(150, 180), wxSize(320, 280));
    auto* box     = new LabeledStaticBox(&dialog, "Settings", wxPoint(20, 20), wxSize(260, 200));
    auto* sibling = new wxWindow(&dialog, wxID_ANY, wxPoint(60, 80), wxSize(50, 25));
    auto* child   = new wxWindow(box, wxID_ANY, wxPoint(130, 100), wxSize(50, 25));
    auto* hidden  = new wxWindow(&dialog, wxID_ANY, wxPoint(60, 150), wxSize(50, 25));
    hidden->Hide();

    // Inspect the actual paint DC after the custom handler has run. Unlike a
    // screenshot, GetClipRgn does not depend on other windows covering the test.
    wxRegion captured_region;
    int capture_status = 0;
    wxEvtHandler probe;
    probe.Bind(wxEVT_PAINT, [&](wxPaintEvent& event) {
        wxPaintDC dc(box);
        probe.GetNextHandler()->ProcessEvent(event);
        const HRGN region = ::CreateRectRgn(0, 0, 0, 0);
        capture_status    = ::GetClipRgn(reinterpret_cast<HDC>(dc.GetHDC()), region);
        captured_region   = wxRegion(reinterpret_cast<WXHRGN>(region));
        event.Skip(false);
    });
    // PickDC always sets a clip region on a sized box, so capture_status stays 0 only when no paint
    // reached the probe. Refresh()+Update() alone is not enough: on a busy desktop the WM_PAINT after
    // dialog.Move + Show was once not delivered by Update() (edgebuild job 3252). Force a synchronous
    // paint with RedrawWindow(RDW_UPDATENOW) and pump this thread's queued messages between tries,
    // within a bounded wait, until the probe has seen one.
    int paint_attempts = 0;
    const auto repaint = [&] {
        capture_status = 0;
        paint_attempts = 0;
        box->PushEventHandler(&probe);
        const HWND hwnd     = reinterpret_cast<HWND>(box->GetHWND());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            ++paint_attempts;
            ::RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
            if (capture_status != 0)
                break;
            MSG msg;
            while (capture_status == 0 && ::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
            if (capture_status != 0)
                break;
            ::Sleep(10);
        } while (std::chrono::steady_clock::now() < deadline);
        box->PopEventHandler();
    };

    dialog.ShowWithoutActivating();
    repaint();

    CAPTURE(paint_attempts);
    REQUIRE(capture_status == 1);
    const auto center_in_box = [box](wxWindow* control) {
        const wxRect rect = control->GetScreenRect();
        return rect.GetPosition() + wxPoint(rect.width / 2, rect.height / 2) - box->GetScreenPosition();
    };
    CHECK(captured_region.Contains(center_in_box(sibling)) == wxOutRegion);
    CHECK(captured_region.Contains(center_in_box(child)) == wxOutRegion);
    CHECK(captured_region.Contains(center_in_box(hidden)) == wxInRegion);
    CHECK(captured_region.Contains(wxPoint(10, 30)) == wxInRegion);

    // Moving the dialog changes the screen coordinates. Showing another control
    // must exclude it on the next paint without retaining the old clip region.
    dialog.Move(wxPoint(350, 320));
    hidden->Show();
    repaint();
    CAPTURE(paint_attempts);
    REQUIRE(capture_status == 1);
    CHECK(captured_region.Contains(center_in_box(sibling)) == wxOutRegion);
    CHECK(captured_region.Contains(center_in_box(child)) == wxOutRegion);
    CHECK(captured_region.Contains(center_in_box(hidden)) == wxOutRegion);
    CHECK(captured_region.Contains(wxPoint(10, 30)) == wxInRegion);
}
#endif
