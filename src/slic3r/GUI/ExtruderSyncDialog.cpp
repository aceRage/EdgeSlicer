#include "ExtruderSyncDialog.hpp"

#include <algorithm>

#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "UnsavedChangesDialog.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

namespace Slic3r {
namespace GUI {

ExtruderSyncDialog::ExtruderSyncDialog(wxWindow *parent, const DynamicPrintConfig &config, const ExtruderSyncPlan &plan,
                                       size_t source_extruder, const std::vector<wxString> &names,
                                       const std::vector<std::pair<wxString, wxString>> &labels)
    : DPIDialog(parent, wxID_ANY, _L("Copy parameters"), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
{
    SetBackgroundColour(StateColor::darkModeColorFor(wxColour("#FFFFFF")));
    auto *top = new wxBoxSizer(wxVERTICAL);

    auto add_text = [](wxWindow *on, const wxString &text, const wxFont &font) {
        auto *label = new wxStaticText(on, wxID_ANY, text);
        label->SetFont(font);
        return label;
    };

    wxString to_names;
    for (size_t e = 0; e < names.size(); ++e)
        if (e != source_extruder)
            to_names += (to_names.empty() ? "" : ", ") + names[e];
    auto *header = add_text(this, wxString::Format(_L("Copy the following parameters of %s to %s?"), names[source_extruder], to_names),
                            Label::Body_13);
    top->Add(header, 0, wxALL, FromDIP(16));

    // Over the list: a tick for everything, and a filter when the list holds both changed and only differing values.
    auto *options = new wxBoxSizer(wxHORIZONTAL);
    options->Add(add_all_box(this, 0, true), 0, wxALIGN_CENTER_VERTICAL);
    options->Add(add_text(this, _L("Select all"), Label::Body_13), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
    const auto changed = std::count_if(plan.rows.begin(), plan.rows.end(), [](const ExtruderSyncRow &row) { return row.modified; });
    if (changed > 0 && size_t(changed) < plan.rows.size()) {
        auto *only = new ::CheckBox(this);
        only->SetToolTip(_L("Only show modified values"));
        only->Bind(wxEVT_TOGGLEBUTTON, [this, only](wxCommandEvent &evt) {
            evt.Skip();
            show_modified_only(only->GetValue());
        });
        options->Add(only, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(24));
        options->Add(add_text(this, _L("Only show modified values"), Label::Body_13), 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
    }
    top->Add(options, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(16));

    // The list: the setting, the value to copy, then what each other extruder has now with its tick.
    m_list = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
    m_list->SetBackgroundColour(GetBackgroundColour());
    m_list->SetScrollRate(0, FromDIP(8));
    auto *grid = new wxFlexGridSizer(int(names.size()) + 1, FromDIP(6), FromDIP(20));
    auto  add_cell = [&](::CheckBox *check, wxWindow *text) {
        auto *cell = new wxBoxSizer(wxHORIZONTAL);
        cell->Add(check, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
        cell->Add(text, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(cell, 0, wxALIGN_CENTER_VERTICAL);
    };

    grid->AddSpacer(0);
    grid->Add(add_text(m_list, names[source_extruder], Label::Head_13), 0, wxALIGN_CENTER_VERTICAL);
    for (size_t e = 0; e < names.size(); ++e)
        if (e != source_extruder)
            add_cell(add_all_box(m_list, e, false), add_text(m_list, names[e], Label::Head_13));

    for (size_t r = 0; r < plan.rows.size(); ++r) {
        const ExtruderSyncRow &row     = plan.rows[r];
        const wxString        &section = labels[r].first;
        const wxString        &setting = labels[r].second;
        if (r == 0 || labels[r - 1].first != section) {
            bool section_changed = false;
            for (size_t k = r; k < plan.rows.size() && labels[k].first == section; ++k)
                section_changed |= plan.rows[k].modified;
            for (size_t c = 0; c <= names.size(); ++c) {
                auto *text = add_text(m_list, c == 0 ? section : wxString(), Label::Head_13);
                grid->Add(text, 0, wxTOP, FromDIP(6));
                if (!section_changed)
                    m_unmodified.push_back(text);
            }
        }

        auto value  = [&](int index) { return get_string_value(row.key + "#" + std::to_string(index), config); };
        auto filter = [&](wxWindow *window) {
            if (!row.modified)
                m_unmodified.push_back(window);
        };
        auto *name = add_text(m_list, setting, Label::Body_13);
        auto *from = add_text(m_list, value(row.from), Label::Body_13);
        if (row.modified) {
            name->SetForegroundColour(wxGetApp().get_label_clr_modified());
            from->SetForegroundColour(wxGetApp().get_label_clr_modified());
        }
        filter(name);
        filter(from);
        grid->Add(name, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(10));
        grid->Add(from, 0, wxALIGN_CENTER_VERTICAL);
        for (size_t e = 0; e < names.size(); ++e) {
            if (e == source_extruder)
                continue;
            auto *text = add_text(m_list, row.to[e] < 0 ? wxString() : value(row.to[e]), Label::Body_13);
            filter(text);
            if (row.to[e] < 0) {
                grid->Add(text);
                continue;
            }
            auto *check = new ::CheckBox(m_list);
            check->SetToolTip(setting + " (" + names[e] + ")");
            check->SetValue(row.modified);
            check->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent &evt) {
                evt.Skip();
                update_all_boxes();
            });
            filter(check);
            add_cell(check, text);
            m_cells.push_back({ check, { row.key, row.from, row.to[e] }, e, row.modified });
        }
    }
    auto *list_sizer = new wxBoxSizer(wxVERTICAL);
    list_sizer->Add(grid, 0, wxRIGHT, FromDIP(24)); // room for the scroll bar
    m_list->SetSizer(list_sizer);
    const wxSize size = list_sizer->GetMinSize();
    m_list->SetMinSize(wxSize(size.x, std::min(size.y, FromDIP(420))));
    m_list->FitInside();
    top->Add(m_list, 1, wxEXPAND | wxLEFT, FromDIP(16));

    if (plan.withheld) {
        auto *note = add_text(this, withheld_note(), Label::Body_12);
        note->Wrap(std::max(size.x, FromDIP(360)));
        top->Add(note, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
    }

    auto *buttons = new DialogButtons(this, { "Yes", "No" });
    buttons->GetYES()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { EndModal(wxID_YES); });
    buttons->GetNO()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { EndModal(wxID_NO); });
    SetEscapeId(wxID_NO);
    top->AddSpacer(FromDIP(12));
    top->Add(buttons, 0, wxEXPAND);

    update_all_boxes();
    header->Wrap(std::max(size.x, FromDIP(360)));
    SetSizer(top);
    top->SetSizeHints(this);
    wxGetApp().UpdateDlgDarkUI(this);
    CenterOnParent();
}

::CheckBox *ExtruderSyncDialog::add_all_box(wxWindow *parent, size_t extruder, bool all_extruders)
{
    auto *all = new ::CheckBox(parent);
    all->SetToolTip(_L("Select all"));
    all->Bind(wxEVT_TOGGLEBUTTON, [this, all, extruder, all_extruders](wxCommandEvent &evt) {
        evt.Skip();
        for (const Cell &cell : m_cells)
            if ((all_extruders || cell.extruder == extruder) && cell.check->IsShown())
                cell.check->SetValue(all->GetValue());
        update_all_boxes();
    });
    m_all_boxes.push_back({ all, extruder, all_extruders });
    return all;
}

void ExtruderSyncDialog::update_all_boxes()
{
    for (const AllBox &all : m_all_boxes) {
        size_t shown = 0, ticked = 0;
        for (const Cell &cell : m_cells)
            if ((all.all_extruders || cell.extruder == all.extruder) && cell.check->IsShown()) {
                ++shown;
                ticked += cell.check->GetValue();
            }
        all.check->Enable(shown > 0);
        all.check->SetValue(shown > 0 && ticked == shown);
        all.check->SetHalfChecked(ticked > 0 && ticked < shown);
    }
}

void ExtruderSyncDialog::show_modified_only(bool modified_only)
{
    for (wxWindow *window : m_unmodified)
        window->Show(!modified_only);
    // A hidden value is never copied.
    if (modified_only)
        for (const Cell &cell : m_cells)
            if (!cell.modified)
                cell.check->SetValue(false);
    update_all_boxes();
    m_list->FitInside();
    m_list->Layout();
}

std::vector<ExtruderSyncCopy> ExtruderSyncDialog::copies() const
{
    std::vector<ExtruderSyncCopy> out;
    for (const Cell &cell : m_cells)
        if (cell.check->GetValue())
            out.push_back(cell.copy);
    return out;
}

wxString ExtruderSyncDialog::withheld_note()
{
    return _L("Some settings differ but cannot be copied: the extruders have a different drive or nozzle flow type.");
}

void ExtruderSyncDialog::on_dpi_changed(const wxRect &)
{
    for (const AllBox &all : m_all_boxes)
        all.check->Rescale();
    for (const Cell &cell : m_cells)
        cell.check->Rescale();
    Fit();
    Refresh();
}

} // namespace GUI
} // namespace Slic3r
