#include "TabVisibilityPopup.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

namespace Slic3r::GUI {

TabVisibilityPopup::TabVisibilityPopup(wxWindow*                                     parent,
                                       const std::vector<Row>&                       rows,
                                       std::function<void(const std::string&, bool)> on_toggle,
                                       std::function<void()>                         on_show_all,
                                       std::function<void()>                         on_dismissed)
#ifdef __WXMAC__
    : TabVisibilityPopupBase(parent)
#else
    : TabVisibilityPopupBase(parent, wxBORDER_NONE)
#endif
    , m_rows(rows)
    , m_on_toggle(std::move(on_toggle))
    , m_on_show_all(std::move(on_show_all))
    , m_on_dismissed(std::move(on_dismissed))
{
    const bool     dark   = wxGetApp().dark_mode();
    const wxColour bg     = dark ? wxColour("#2D2D31") : wxColour("#FFFFFF");
    const wxColour border = dark ? wxColour("#4D4D54") : wxColour("#C2C2C2");
    const wxColour text   = dark ? wxColour("#EFEFF0") : wxColour("#262E30");
    const wxColour grey   = dark ? wxColour("#818183") : wxColour("#909090");

    // A 1 px border: the popup's own background shows around the panel.
    SetBackgroundColour(border);
    m_panel = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL);
    m_panel->SetBackgroundColour(bg);

    auto* sizer = new wxBoxSizer(wxVERTICAL);
    auto* title = new wxStaticText(m_panel, wxID_ANY, _L("Shown tabs"));
    title->SetFont(Label::Head_14);
    title->SetForegroundColour(text);
    sizer->Add(title, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(12));
    sizer->AddSpacer(FromDIP(6));

    for (size_t i = 0; i < m_rows.size(); ++i) {
        const Row& row  = m_rows[i];
        auto*      line = new wxBoxSizer(wxHORIZONTAL);
        auto*      box  = new ::CheckBox(m_panel);
        box->SetBackgroundColour(bg);
        box->SetValue(row.locked || row.shown);
        box->Enable(!row.locked);
        wxString label = row.label;
        if (row.locked)
            label += " (" + _L("always shown") + ")";
        auto* name = new wxStaticText(m_panel, wxID_ANY, label);
        name->SetFont(Label::Body_14);
        name->SetForegroundColour(row.locked ? grey : text);
        line->Add(box, 0, wxALIGN_CENTER_VERTICAL);
        line->Add(name, 1, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        sizer->AddSpacer(FromDIP(4));
        sizer->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(12));
        m_boxes.push_back(box);
        m_names.push_back(name);

        if (row.locked)
            continue;
#ifndef __WXMAC__ // macOS: the popup holds the mouse; see ProcessLeftUp
        box->Bind(wxEVT_TOGGLEBUTTON, [this, i](wxCommandEvent& e) {
            e.Skip();
            if (m_on_toggle)
                m_on_toggle(m_rows[i].key, m_boxes[i]->GetValue());
        });
        // A click on the name toggles too.
        name->Bind(wxEVT_LEFT_DOWN, [this, i](wxMouseEvent&) {
            toggle(i);
            m_boxes[i]->SetFocus();
        });
#endif
    }

    m_show_all = new Button(m_panel, _L("Show all tabs"));
    m_show_all->SetBackgroundColor(StateColor(std::pair{dark ? wxColour("#3E3E45") : wxColour("#DFDFDF"), (int) StateColor::Hovered},
                                              std::pair{dark ? wxColour("#2D2D31") : wxColour("#FFFFFF"), (int) StateColor::Normal},
                                              std::pair{bg, (int) StateColor::Disabled}));
    m_show_all->SetBorderColor(StateColor(std::pair{grey, (int) StateColor::Disabled}, std::pair{border, (int) StateColor::Normal}));
    m_show_all->SetTextColor(StateColor(std::pair{grey, (int) StateColor::Disabled}, std::pair{text, (int) StateColor::Normal}));
    m_show_all->SetFont(Label::Body_14);
    m_show_all->SetCornerRadius(FromDIP(4));
    m_show_all->SetMinSize(wxSize(-1, FromDIP(28)));
    m_show_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { show_all(); });
    // Always usable: it also clears tabs hidden while they are not there (a plugin not loaded).
    sizer->Add(m_show_all, 0, wxEXPAND | wxALL, FromDIP(12));

    m_panel->SetSizer(sizer);
    sizer->SetSizeHints(m_panel);

    auto* outer = new wxBoxSizer(wxVERTICAL);
    outer->Add(m_panel, 1, wxEXPAND | wxALL, 1);
    SetSizer(outer);
    outer->SetSizeHints(this);

    // Esc closes; Tab / Shift+Tab move between the checkboxes and the button, Space toggles.
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
        if (e.GetKeyCode() == WXK_ESCAPE) {
            close();
            return;
        }
        if (e.GetKeyCode() == WXK_TAB) {
            const int flags = e.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward;
            wxWindow* focus = wxWindow::FindFocus();
            if (focus != nullptr && focus->GetParent() == m_panel)
                focus->Navigate(flags);
            else
                m_panel->NavigateIn(flags);
            return;
        }
        e.Skip();
    });
}

void TabVisibilityPopup::popup_at(const wxPoint& pos)
{
    Position(pos, wxSize(0, 0));
#ifdef __WXMAC__
    // Already placed: FFPopupWindow::Popup(nullptr) only shows it and takes the mouse. A checkbox
    // cannot take the focus on macOS unless Full Keyboard Access is on, so none is given.
    TabVisibilityPopupBase::Popup(nullptr);
#else
    wxWindow* focus = nullptr;
    for (::CheckBox* b : m_boxes)
        if (b->IsEnabled()) {
            focus = b;
            break;
        }
    Popup(focus != nullptr ? focus : static_cast<wxWindow*>(m_show_all));
#endif
}

void TabVisibilityPopup::toggle(size_t row)
{
    ::CheckBox* b = m_boxes[row];
    b->SetValue(!b->GetValue());
    if (m_on_toggle)
        m_on_toggle(m_rows[row].key, b->GetValue());
}

void TabVisibilityPopup::show_all()
{
    if (m_on_show_all)
        m_on_show_all();
    for (::CheckBox* b : m_boxes)
        b->SetValue(true);
}

void TabVisibilityPopup::close()
{
#ifdef __WXMAC__
    Dismiss(); // FFPopupWindow: the hide calls OnDismiss
#else
    DismissAndNotify();
#endif
}

int TabVisibilityPopup::target_at(const wxPoint& pnt) const
{
    const wxPoint at = ClientToScreen(pnt);
    if (m_show_all->GetScreenRect().Contains(at))
        return SHOW_ALL;
    for (size_t i = 0; i < m_boxes.size(); ++i) {
        if (m_rows[i].locked)
            continue;
        // The checkbox and its name are one target, as they are elsewhere.
        if (m_boxes[i]->GetScreenRect().Union(m_names[i]->GetScreenRect()).Contains(at))
            return int(i);
    }
    return NO_TARGET;
}

#ifdef __WXMAC__
// A press and a release on the same row (or on "Show all tabs") act, like a click on the control.
// A press outside the popup never comes here: FFPopupWindow closes on it.
void TabVisibilityPopup::ProcessLeftDown(const wxPoint& pnt) { m_pressed = target_at(pnt); }

void TabVisibilityPopup::ProcessLeftUp(const wxPoint& pnt)
{
    const int pressed = m_pressed;
    m_pressed         = NO_TARGET;
    if (pressed == NO_TARGET || target_at(pnt) != pressed)
        return;
    if (pressed == SHOW_ALL)
        show_all();
    else
        toggle(size_t(pressed));
}
#endif

void TabVisibilityPopup::OnDismiss()
{
    TabVisibilityPopupBase::OnDismiss();
    if (m_on_dismissed)
        m_on_dismissed();
    // Gone once the dismiss is handled (never from inside it).
    wxGetApp().CallAfter([this]() { Destroy(); });
}

} // namespace Slic3r::GUI
