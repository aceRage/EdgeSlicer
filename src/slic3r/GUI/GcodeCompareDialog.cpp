#include "GcodeCompareDialog.hpp"

#include "EditGCodeDialog.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "format.hpp"

#include "Widgets/Button.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"

#include <wx/display.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/stc/stc.h>

#include <algorithm>

namespace Slic3r {
namespace GUI {

using GcodeSync::Highlight;
using GcodeSync::LineRange;

namespace {

// Scintilla markers: 2-4 colour the whole line, 5-7 draw a bar in the marker margin (also readable
// without telling the background colours apart). 0-1 stay free like in the editor.
constexpr int GCC_MARK_BG     = 2; // + Highlight - 1
constexpr int GCC_MARK_BAR    = 5; // + Highlight - 1
constexpr int GCC_MARGIN_NUMS = 0;
constexpr int GCC_MARGIN_BARS = 1;

struct DiffPalette
{
    wxColour line[3]; // Yours, System, Conflict: line backgrounds
    wxColour bar[3];  // the same, stronger, for the margin bar and the legend
};

DiffPalette diff_palette(bool dark)
{
    if (dark)
        return {{wxColour("#4A3B12"), wxColour("#173A5E"), wxColour("#5C1F24")},
                {wxColour("#E0A526"), wxColour("#4C9AFF"), wxColour("#FF5A5F")}};
    return {{wxColour("#FFF0C2"), wxColour("#DCEBFF"), wxColour("#FFD9D9")},
            {wxColour("#D49A00"), wxColour("#2F7DE1"), wxColour("#D93A3A")}};
}

} // namespace

GcodeCompareDialog::GcodeCompareDialog(wxWindow *parent, const wxString &title, std::vector<Pane> panes, size_t reference)
    : DPIDialog(parent ? parent : static_cast<wxWindow *>(wxGetApp().mainframe), wxID_ANY, title, wxDefaultPosition, wxDefaultSize,
                wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER | wxMAXIMIZE_BOX)
    , m_panes(std::move(panes))
    , m_reference(std::min(reference, m_panes.empty() ? size_t(0) : m_panes.size() - 1))
{
    SetBackgroundColour(*wxWHITE); // UpdateDlgDarkUI (apply_theme) turns it dark in dark mode
    SetFont(Label::Body_14);
    const int gap = FromDIP(8);
    auto     *v_sizer = new wxBoxSizer(wxVERTICAL);

    // Legend and change navigation.
    auto *top = new wxBoxSizer(wxHORIZONTAL);
    const wxString legend[3] = {_L("Your changes"), _L("EdgeSlicer's changes"), _L("Conflict")};
    bool used[3] = {false, false, false};
    for (const Pane &p : m_panes)
        for (const LineRange &r : p.highlights)
            if (r.kind != Highlight::None)
                used[int(r.kind) - 1] = true;
    m_swatches.assign(3, nullptr);
    for (int k = 0; k < 3; ++k) {
        if (!used[k])
            continue;
        auto *swatch = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(14), FromDIP(14)));
        m_swatches[k] = swatch;
        top->Add(swatch, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap / 2);
        top->Add(new wxStaticText(this, wxID_ANY, legend[k]), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap * 2);
    }
    top->AddStretchSpacer();
    m_change_label = new wxStaticText(this, wxID_ANY, wxEmptyString);
    top->Add(m_change_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    auto *prev = new Button(this, _L("Previous change"));
    prev->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    prev->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { go_to_change(-1); });
    top->Add(prev, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap / 2);
    auto *next = new Button(this, _L("Next change"));
    next->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    next->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { go_to_change(+1); });
    top->Add(next, 0, wxALIGN_CENTER_VERTICAL);
    v_sizer->Add(top, 0, wxEXPAND | wxALL, gap);

    // The panes.
    auto *panes_sizer = new wxBoxSizer(wxHORIZONTAL);
    for (size_t i = 0; i < m_panes.size(); ++i) {
        auto *col    = new wxBoxSizer(wxVERTICAL);
        auto *header = new wxStaticText(this, wxID_ANY, m_panes[i].header);
        header->SetFont(Label::Head_14);
        col->Add(header, 0, wxBOTTOM, gap / 2);
        auto *ed = new wxStyledTextCtrl(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(360), FromDIP(420))
#ifdef _WIN32
                                        , wxBORDER_SIMPLE
#endif
        );
        ed->SetEOLMode(wxSTC_EOL_LF);
        ed->SetLexer(wxSTC_LEX_CONTAINER);
        ed->SetWrapMode(wxSTC_WRAP_NONE);
        ed->SetTabWidth(4);
        ed->SetMarginType(GCC_MARGIN_NUMS, wxSTC_MARGIN_NUMBER);
        ed->SetMarginType(GCC_MARGIN_BARS, wxSTC_MARGIN_SYMBOL);
        ed->SetMarginMask(GCC_MARGIN_NUMS, 0);
        ed->SetMarginMask(GCC_MARGIN_BARS, (1 << GCC_MARK_BAR) | (1 << (GCC_MARK_BAR + 1)) | (1 << (GCC_MARK_BAR + 2)));
        for (int k = 0; k < 3; ++k) {
            ed->MarkerDefine(GCC_MARK_BG + k, wxSTC_MARK_BACKGROUND);
            ed->MarkerDefine(GCC_MARK_BAR + k, wxSTC_MARK_FULLRECT);
        }
        ed->SetText(wxString::FromUTF8(m_panes[i].text));
        for (const LineRange &r : m_panes[i].highlights) {
            if (r.kind == Highlight::None)
                continue;
            const int k = int(r.kind) - 1;
            for (size_t line = r.begin; line < r.end; ++line) {
                ed->MarkerAdd(int(line), GCC_MARK_BG + k);
                ed->MarkerAdd(int(line), GCC_MARK_BAR + k);
            }
        }
        ed->SetReadOnly(true);
        ed->Bind(wxEVT_STC_STYLENEEDED, [ed](wxStyledTextEvent &) { colourise_gcode_view(ed); });
        ed->Bind(wxEVT_STC_UPDATEUI, [this, i](wxStyledTextEvent &evt) {
            if (evt.GetUpdated() & wxSTC_UPDATE_V_SCROLL)
                sync_from(i);
            evt.Skip();
        });
        col->Add(ed, 1, wxEXPAND);
        panes_sizer->Add(col, 1, wxEXPAND | (i + 1 < m_panes.size() ? wxRIGHT : 0), gap);
        m_views.push_back(ed);
    }
    v_sizer->Add(panes_sizer, 1, wxEXPAND | wxLEFT | wxRIGHT, gap);

    auto *dlg_btns = new DialogButtons(this, {"OK"});
    dlg_btns->GetOK()->SetLabel(_L("Close"));
    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { EndModal(wxID_OK); });
    v_sizer->Add(dlg_btns, 0, wxEXPAND | wxTOP, gap);

    // Scroll maps between every pair of panes, and the reference pane's changes.
    m_maps.assign(m_panes.size(), std::vector<std::vector<size_t>>(m_panes.size()));
    for (size_t a = 0; a < m_panes.size(); ++a)
        for (size_t b = 0; b < m_panes.size(); ++b)
            if (a != b)
                m_maps[a][b] = GcodeSync::line_map(m_panes[a].text, m_panes[b].text);
    if (!m_panes.empty())
        for (const LineRange &r : m_panes[m_reference].highlights)
            if (r.kind != Highlight::None)
                m_changes.push_back(r.begin);

    apply_theme();
    SetSizerAndFit(v_sizer);
    // Wide enough for the panes on most screens, never larger than the display.
    const wxRect area  = wxDisplay(wxDisplay::GetFromWindow(this) == wxNOT_FOUND ? 0 : wxDisplay::GetFromWindow(this)).GetClientArea();
    const int    width = std::min(area.GetWidth() * 9 / 10, FromDIP(int(460 * std::max<size_t>(m_panes.size(), 1))));
    const int    height = std::min(area.GetHeight() * 8 / 10, FromDIP(720));
    SetSize(wxSize(width, height));
    CenterOnParent();
    update_change_label();
}

void GcodeCompareDialog::apply_theme()
{
    // The dialog's own colours first: it walks every child, so the views and the legend boxes are
    // coloured after it.
    wxGetApp().UpdateDlgDarkUI(this);
    const DiffPalette pal = diff_palette(wxGetApp().dark_mode());
    for (wxStyledTextCtrl *ed : m_views) {
        apply_gcode_view_theme(ed);
        for (int k = 0; k < 3; ++k) {
            ed->MarkerSetBackground(GCC_MARK_BG + k, pal.line[k]);
            ed->MarkerSetForeground(GCC_MARK_BAR + k, pal.bar[k]);
            ed->MarkerSetBackground(GCC_MARK_BAR + k, pal.bar[k]);
        }
        ed->SetMarginWidth(GCC_MARGIN_NUMS, ed->TextWidth(wxSTC_STYLE_LINENUMBER, "_9999"));
        ed->SetMarginWidth(GCC_MARGIN_BARS, FromDIP(5));
        ed->Colourise(0, -1);
    }
    for (int k = 0; k < 3; ++k)
        if (m_swatches[k] != nullptr) {
            m_swatches[k]->SetBackgroundColour(pal.bar[k]);
            m_swatches[k]->Refresh();
        }
}

void GcodeCompareDialog::sync_from(size_t pane)
{
    if (m_syncing || pane >= m_views.size())
        return;
    m_syncing = true;
    const int top = m_views[pane]->GetFirstVisibleLine();
    for (size_t other = 0; other < m_views.size(); ++other) {
        if (other == pane)
            continue;
        const std::vector<size_t> &map = m_maps[pane][other];
        const size_t target = map.empty() ? 0 : map[std::min(size_t(std::max(top, 0)), map.size() - 1)];
        if (m_views[other]->GetFirstVisibleLine() != int(target))
            m_views[other]->SetFirstVisibleLine(int(target));
    }
    m_syncing = false;
}

void GcodeCompareDialog::go_to_change(int step)
{
    if (m_changes.empty() || m_views.empty())
        return;
    const int n = int(m_changes.size());
    m_change    = m_change < 0 ? (step > 0 ? 0 : n - 1) : (m_change + step + n) % n;
    wxStyledTextCtrl *ed = m_views[m_reference];
    const int line = int(m_changes[size_t(m_change)]);
    ed->SetFirstVisibleLine(std::max(0, line - 3));
    sync_from(m_reference);
    update_change_label();
}

void GcodeCompareDialog::update_change_label()
{
    if (m_change_label == nullptr)
        return;
    const wxString text = m_changes.empty() ? _L("No differences") :
                          m_change < 0      ? format_wxstr(_L("%1% changes"), m_changes.size()) :
                                              format_wxstr(_L("Change %1% of %2%"), m_change + 1, m_changes.size());
    m_change_label->SetLabel(text);
    Layout();
}

void GcodeCompareDialog::on_dpi_changed(const wxRect &)
{
    apply_theme();
    Layout();
    Refresh();
}

void GcodeCompareDialog::on_sys_color_changed()
{
    apply_theme();
    Refresh();
}

void GcodeCompareDialog::show_two_way(wxWindow *parent, const wxString &title, const std::string &yours, const std::string &system,
                                      const wxString &yours_header, const wxString &system_header)
{
    const std::string a = GcodeSync::normalise(yours), b = GcodeSync::normalise(system);
    const GcodeSync::DiffRanges r = GcodeSync::diff_ranges(a, b, Highlight::Yours, Highlight::System);
    GcodeCompareDialog dlg(parent, title, {{yours_header, a, r.a}, {system_header, b, r.b}}, 0);
    dlg.ShowModal();
}

void GcodeCompareDialog::show_three_way(wxWindow *parent, const wxString &title, const std::string &base, const std::string &yours,
                                        const std::string &system)
{
    const std::string b = GcodeSync::normalise(base), y = GcodeSync::normalise(yours), s = GcodeSync::normalise(system);
    const GcodeSync::Diff3Result merge = GcodeSync::diff3(b, y, s);
    // Each side against the base: what the user changed, what EdgeSlicer changed.
    const std::vector<LineRange> yours_marks  = GcodeSync::diff_ranges(b, y, Highlight::None, Highlight::Yours).b;
    const std::vector<LineRange> system_marks = GcodeSync::diff_ranges(b, s, Highlight::None, Highlight::System).b;
    GcodeCompareDialog dlg(parent, title,
                           {{_L("Yours"), y, yours_marks},
                            {merge.clean ? _L("After the update") : _L("After the update (conflicts marked)"), merge.merged,
                             GcodeSync::merged_ranges(merge)},
                            {_L("System G-code"), s, system_marks}},
                           1);
    dlg.ShowModal();
}

} // namespace GUI
} // namespace Slic3r
