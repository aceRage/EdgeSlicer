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
    : PopupWindow(parent, wxBORDER_NONE)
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
        auto*      box  = new CheckBox(m_panel);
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
        sizer->Add(line, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(4));
        sizer->Last()->SetBorder(FromDIP(12));
        m_boxes.push_back(box);

        if (row.locked)
            continue;
        box->Bind(wxEVT_TOGGLEBUTTON, [this, i](wxCommandEvent& e) {
            e.Skip();
            if (m_on_toggle)
                m_on_toggle(m_rows[i].key, m_boxes[i]->GetValue());
        });
        // A click on the name toggles too.
        name->Bind(wxEVT_LEFT_DOWN, [this, i](wxMouseEvent&) {
            CheckBox* b = m_boxes[i];
            b->SetValue(!b->GetValue());
            b->SetFocus();
            if (m_on_toggle)
                m_on_toggle(m_rows[i].key, b->GetValue());
        });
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
    m_show_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_on_show_all)
            m_on_show_all();
        for (size_t i = 0; i < m_boxes.size(); ++i)
            m_boxes[i]->SetValue(true);
    });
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
            DismissAndNotify();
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
    wxWindow* focus = nullptr;
    for (CheckBox* b : m_boxes)
        if (b->IsEnabled()) {
            focus = b;
            break;
        }
    Popup(focus != nullptr ? focus : static_cast<wxWindow*>(m_show_all));
}

void TabVisibilityPopup::OnDismiss()
{
    PopupWindow::OnDismiss();
    if (m_on_dismissed)
        m_on_dismissed();
    // Gone once the dismiss is handled (never from inside it).
    wxGetApp().CallAfter([this]() { Destroy(); });
}

} // namespace Slic3r::GUI
