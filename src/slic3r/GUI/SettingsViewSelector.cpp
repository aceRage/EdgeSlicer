#include "SettingsViewSelector.hpp"

#include "CustomViewDialog.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/SegmentedToggle.hpp"
#include "Widgets/StaticBox.hpp"
#include "Widgets/StateColor.hpp"

#include "libslic3r/SettingsView.hpp"

#include <wx/sizer.h>

namespace Slic3r {
namespace GUI {

namespace {

// Segment order: index == int(ViewChoice).
constexpr int settings_view_segment_min_width_dip = 56;
constexpr int settings_view_combo_width_dip       = 96;

wxString settings_view_segment_label(int index)
{
    switch (index) {
    case 0: return _L("Basic");
    case 1: return _L("Advanced");
    case 2: return "Bambu"; // a name, not translated
    default: return _CTX(L_CONTEXT("Custom", "Settings view"), "Settings view");
    }
}

wxString settings_view_segment_tip(int index)
{
    switch (index) {
    case 0: return _L("The most used settings.");
    case 1: return _L("Every setting.");
    case 2:
        return _L("The settings Bambu Studio shows, in EdgeSlicer's layout. Settings you have changed stay visible.");
    default:
        return _L("Your own choice: right-click a setting, a section title or a page to hide it, or use the gear. Settings you have changed stay visible.");
    }
}

} // namespace

SettingsViewSelector::SettingsViewSelector(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE)
{
    // The header row is a StaticBox, which paints a colour of its own.
    SetBackgroundColour(StaticBox::GetParentBackgroundColor(parent));
    SetName(_L("Settings view"));
    SetToolTip(_L("Settings view"));

    std::vector<wxString> labels;
    for (int i = 0; i < view_choice_count; ++i)
        labels.push_back(settings_view_segment_label(i));

    m_toggle = new SegmentedToggle(this, labels, 0, SegmentedToggle::Style::Pill);
    m_toggle->setButtonMinWidth(settings_view_segment_min_width_dip);
    m_toggle->SetName(_L("Settings view"));
    for (int i = 0; i < view_choice_count; ++i)
        m_toggle->setSegmentToolTip(i, settings_view_segment_tip(i));
    m_toggle->bindSelectionCallback([this](int index) { choose(index); });

    m_combo = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(Label::RoomDIP(settings_view_combo_width_dip, this), -1), 0,
                           nullptr, wxCB_READONLY);
    for (int i = 0; i < view_choice_count; ++i)
        m_combo->Append(settings_view_segment_label(i));
    m_combo->SetName(_L("Settings view"));
    wxString tip = _L("Settings view") + "\n";
    for (int i = 0; i < view_choice_count; ++i)
        tip += "\n" + settings_view_segment_label(i) + ": " + settings_view_segment_tip(i);
    m_combo->SetToolTip(tip);
    m_combo->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { choose(m_combo->GetSelection()); });

    auto* sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_toggle, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(m_combo, 0, wxALIGN_CENTER_VERTICAL);
    m_customize = new ScalableButton(this, wxID_ANY, "settings_view_gear", wxEmptyString, wxDefaultSize, wxDefaultPosition,
                                     wxBU_EXACTFIT | wxNO_BORDER, true);
    m_customize->SetBackgroundColour(GetBackgroundColour());
    m_customize->SetName(_L("Customize view"));
    m_customize->SetToolTip(_L("Customize view"));
    m_customize->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        CallAfter([this]() { show_custom_view_dialog(this); });
    });
    m_customize->Hide();
    sizer->Add(m_customize, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(4));
    SetSizer(sizer);

    // The header rows are crowded (the sidebar also holds Global / Objects and three icons): fall back to
    // the dropdown while the pill does not fit.
    parent->Bind(wxEVT_SIZE, &SettingsViewSelector::on_parent_size, this);

    update_from_app();

    // One more pass once the window is shown and the parent row has its real size.
    CallAfter([this]() { update_layout(); });
}

void SettingsViewSelector::choose(int index)
{
    if (index < 0 || index >= view_choice_count)
        return;
    const ViewChoice choice = ViewChoice(index);
    // Re-entrancy: save_view_choice() refreshes every tab, which calls update_from_app() on this control.
    CallAfter([choice]() { wxGetApp().save_view_choice(choice); });
}

void SettingsViewSelector::update_from_app()
{
    const ViewChoice choice = wxGetApp().get_view_choice();
    m_toggle->setSelected(int(choice));
    if (m_combo->GetSelection() != int(choice))
        m_combo->SetSelection(int(choice));
    const bool room_changes = m_customize->IsShown() != (choice == ViewChoice::Custom);
    m_customize->Show(choice == ViewChoice::Custom);
    apply_visibility();
    if (room_changes)
        update_layout();
}

void SettingsViewSelector::apply_visibility()
{
    m_toggle->Show(!m_narrow);
    m_combo->Show(m_narrow);
    // Best sizes cached while the window was not yet laid out / sized are stale: drop them so the pill
    // gets the same final size on the first layout as after any later one.
    m_toggle->InvalidateBestSize();
    m_combo->InvalidateBestSize();
    InvalidateBestSize();
    Layout();
    Fit();
    if (wxWindow* parent = GetParent()) {
        parent->Layout();
        // The header's height comes from the sizer that owns the header panel, one level up.
        parent->InvalidateBestSize();
        if (wxWindow* grand = parent->GetParent())
            grand->Layout();
    }
}

void SettingsViewSelector::on_parent_size(wxSizeEvent& evt)
{
    evt.Skip();
    if (m_layout_pending)
        return;
    m_layout_pending = true;
    CallAfter([this]() {
        m_layout_pending = false;
        update_layout();
    });
}

void SettingsViewSelector::update_layout()
{
    wxWindow* parent = GetParent();
    if (parent == nullptr || parent->GetSizer() == nullptr)
        return;
    // Always re-measure and re-fit: the first layout ran before the parent row had its final size, so a
    // size that differs from the best size must be corrected even when the narrow flag does not change.
    m_toggle->InvalidateBestSize();
    m_combo->InvalidateBestSize();
    InvalidateBestSize();
    const int available   = parent->GetClientSize().x;
    const int toggle_w    = m_toggle->GetBestSize().x;
    const int combo_w     = m_combo->GetBestSize().x;
    const int row_min_now = parent->GetSizer()->CalcMin().x;
    // The row's minimum width if the pill were shown instead of whatever is shown now.
    const int with_toggle = row_min_now - (m_narrow ? combo_w : toggle_w) + toggle_w;
    const bool narrow     = with_toggle > available;
    if (narrow != m_narrow) {
        m_narrow = narrow;
        apply_visibility();
    } else if (GetSize() != GetBestSize()) {
        Layout();
        Fit();
        parent->Layout();
    }
}

void SettingsViewSelector::msw_rescale()
{
    m_toggle->setButtonMinWidth(settings_view_segment_min_width_dip);
    m_combo->SetMinSize(wxSize(Label::RoomDIP(settings_view_combo_width_dip, this), -1));
    m_combo->Rescale();
    m_customize->msw_rescale();
    apply_visibility();
    update_layout();
}

void SettingsViewSelector::sys_color_changed()
{
    SetBackgroundColour(StaticBox::GetParentBackgroundColor(GetParent()));
    m_toggle->SetBackgroundColour(GetParent()->GetBackgroundColour());
    m_combo->Rescale();
    m_customize->SetBackgroundColour(GetBackgroundColour());
    m_customize->msw_rescale();
    Refresh();
    if (m_height > 0)
        set_height(m_height); // Rescale() measured the box again
}

int SettingsViewSelector::narrow_width() const
{
    return m_combo->GetEffectiveMinSize().x + (m_customize->IsShown() ? m_customize->GetEffectiveMinSize().x + FromDIP(4) : 0);
}

void SettingsViewSelector::set_height(int height)
{
    m_height = height;
    m_toggle->setHeight(height);
    m_combo->SetMinSize(wxSize(m_combo->GetMinSize().x, height));
    apply_visibility();
}

} // namespace GUI
} // namespace Slic3r
