#include "TabDropDown.hpp"
#include "ComboBox.hpp"

static constexpr int COMBO_MARGIN_X = 12; // DIP; the sidebar's content margin (SidebarProps::ContentMargin())
static constexpr int COMBO_MARGIN_Y = 6;
static constexpr int COMBO_HEIGHT   = 26;

TabDropDown::TabDropDown(wxWindow *parent, wxWindowID id, const wxPoint &pos, const wxSize &size, long style, long combo_style)
    : TabCtrl(parent, id, pos, size, style)
{
    m_combo = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0, nullptr, combo_style);
    m_outer = new wxBoxSizer(wxVERTICAL);
    SetSizer(m_outer, false); // the strip's sizer stays, inside the new one
    m_row   = new wxBoxSizer(wxVERTICAL);
    m_row->AddSpacer(0);
    m_row->Add(m_combo, 0, wxEXPAND | wxLEFT | wxRIGHT);
    m_row->AddSpacer(0);
    m_outer->Add(sizer, 1, wxEXPAND);
    m_outer->Add(m_row, 0, wxEXPAND);
    m_row->ShowItems(false);
    updateMetrics();

    // A pick from the list, or an arrow key on the closed one. The wheel over the closed list is left to the
    // page: ComboBox does not handle it.
    m_combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &e) {
        const int item = e.GetInt();
        if (item >= 0 && item < int(GetCount()))
            SelectItem(item);
    });
    // Tab leaves the whole control, as it does from the strip: this window is no tab-traversal panel of its own.
    m_combo->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent &e) {
        if (e.GetKeyCode() == WXK_TAB && !m_combo->is_drop_down())
            Navigate(e.ShiftDown() ? wxNavigationKeyEvent::IsBackward : wxNavigationKeyEvent::IsForward);
        else
            e.Skip();
    });
}

bool TabDropDown::SetFont(wxFont const &font)
{
    TabCtrl::SetFont(font);
    m_combo->SetFont(font.Bold()); // the page shown is bold, as the selected tab is
    m_combo->Rescale();
    return true;
}

void TabDropDown::SetFocus()
{
    if (m_dropdown)
        m_combo->SetFocus();
    else
        TabCtrl::SetFocus();
}

void TabDropDown::Rescale()
{
    TabCtrl::Rescale();
    m_combo->Rescale();
    updateMetrics();
    relayout();
}

void TabDropDown::updateMetrics()
{
    m_combo->SetMinSize(wxSize(-1, FromDIP(COMBO_HEIGHT)));
    m_row->GetItem(size_t(0))->AssignSpacer(0, FromDIP(COMBO_MARGIN_Y));
    m_row->GetItem(size_t(1))->SetBorder(FromDIP(COMBO_MARGIN_X));
    m_row->GetItem(size_t(2))->AssignSpacer(0, FromDIP(1)); // the settings panel leaves its own space below
    m_row->ShowItems(m_dropdown); // a new spacer is a shown one
}

void TabDropDown::relayout()
{
    if (m_combo == nullptr) // still being built
        return;
    const bool dropdown = GetCount() > 1;
    if (dropdown != m_dropdown) {
        m_dropdown = dropdown;
        if (!dropdown)
            m_combo->CloseDropdown();
        m_row->ShowItems(dropdown);
        sizer->ShowItems(!dropdown);
        InvalidateBestSize();
        // The two looks differ in height: the panel around this one's parent lays itself out again, later.
        if (GetParent() != nullptr)
            GetParent()->PostSizeEventToParent();
    }
    if (m_dropdown)
        sizer->ShowItems(false); // AppendItem() adds its tab shown
    else
        TabCtrl::relayout();
    Layout();
}

void TabDropDown::itemsChanged()
{
    if (m_combo == nullptr)
        return;
    const unsigned count = GetCount();
    bool           rows  = m_combo->GetCount() != count;
    for (unsigned i = 0; i < count; ++i) {
        const wxString text = GetItemText(i);
        if (i >= m_combo->GetCount())
            m_combo->Append(text);
        else if (m_combo->GetString(i) != text) {
            m_combo->SetString(i, text);
            rows = true;
        }
    }
    while (m_combo->GetCount() > count)
        m_combo->DeleteOneItem(m_combo->GetCount() - 1);
    if (rows)
        m_combo->CloseDropdown(); // an open list was measured for the old rows
    m_combo->SetSelection(GetSelection());

    // Every row in the colour its tab has when selected (the strip greys the others out, a list does not).
    wxColour shown;
    for (unsigned i = 0; i < count; ++i) {
        const wxColour colour = GetItemTextColour(i).colorForStatesNoDark(StateColor::Checked);
        m_combo->SetItemTextColour(i, colour);
        if (int(i) == GetSelection())
            shown = colour;
    }
    if (shown.IsOk() && shown != m_shown_colour) {
        m_shown_colour = shown;
        m_combo->SetLabelColor(StateColor(shown));
        m_combo->Refresh();
    }
}

void TabDropDown::doRender(wxDC &dc)
{
    if (!m_dropdown)
        TabCtrl::doRender(dc); // the line under the tabs
}
