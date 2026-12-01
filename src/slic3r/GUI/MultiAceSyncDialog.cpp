#include "MultiAceSyncDialog.hpp"

#include <atomic>
#include <thread>

#include <boost/algorithm/string/trim.hpp>
#include <boost/log/trivial.hpp>

#include <wx/checkbox.h>
#include <wx/combobox.h>
#include <wx/dcmemory.h>
#include <wx/progdlg.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/utils.h>

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "SnapmakerLan.hpp"
#include "Widgets/Button.hpp"
#include "../Utils/MultiAceSend.hpp"

namespace Slic3r {
namespace GUI {

namespace {

// The dialog's text width (DIP): wide enough for one short sentence per line, never the whole screen.
constexpr int TEXT_WIDTH = 560;

wxBitmap swatch(const std::string& colour, int size)
{
    wxBitmap   bmp(size, size);
    wxMemoryDC dc(bmp);
    const wxColour fill = colour.empty() ? wxColour() : wxColour(wxString::FromUTF8(colour.c_str()));
    dc.SetPen(wxPen(wxColour(128, 128, 128)));
    if (fill.IsOk()) {
        dc.SetBrush(wxBrush(fill));
    } else {
        dc.SetBrush(*wxTRANSPARENT_BRUSH);
        dc.SetBackground(wxBrush(wxColour(255, 255, 255)));
        dc.Clear();
    }
    dc.DrawRectangle(0, 0, size, size);
    if (!fill.IsOk())
        dc.DrawLine(0, size - 1, size - 1, 0); // no colour reported
    dc.SelectObject(wxNullBitmap);
    return bmp;
}

} // namespace

MultiAceSyncDialog::MultiAceSyncDialog(wxWindow* parent, const std::vector<std::string>& addresses,
                                       std::vector<FilamentSyncMatch::Candidate> candidates, std::vector<std::string> candidate_labels)
    : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("Read from multiACE"), wxDefaultPosition,
                wxDefaultSize, wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
    , m_candidates(std::move(candidates))
    , m_candidate_labels(std::move(candidate_labels))
{
    SetBackgroundColour(*wxWHITE);
    SetFont(wxGetApp().normal_font());
    const int wrap   = FromDIP(TEXT_WIDTH);
    const int border = FromDIP(16);

    auto* main = new wxBoxSizer(wxVERTICAL);

    auto* intro = new wxStaticText(this, wxID_ANY,
                                   _L("Fills the project's filaments from the spools loaded on multiACE. Nothing on the printer changes."));
    intro->Wrap(wrap);
    main->Add(intro, 0, wxLEFT | wxRIGHT | wxTOP, border);

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    row->Add(new wxStaticText(this, wxID_ANY, _L("Printer address")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    wxArrayString choices;
    for (const std::string& a : addresses)
        choices.Add(wxString::FromUTF8(a.c_str()));
    m_address = new wxComboBox(this, wxID_ANY, choices.IsEmpty() ? wxString() : choices[0], wxDefaultPosition, wxSize(FromDIP(240), -1),
                               choices, wxCB_DROPDOWN);
    m_address->SetToolTip(_L("The printer's IP address or host name. EdgeSlicer only reads from multiACE."));
    row->Add(m_address, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_btn_read = new Button(this, _L("Read"));
    m_btn_read->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
    m_btn_read->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { read(); });
    row->Add(m_btn_read, 0, wxALIGN_CENTER_VERTICAL);
    main->Add(row, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, border);

    m_status = new wxStaticText(this, wxID_ANY, wxEmptyString);
    main->Add(m_status, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, border);

    m_table_panel = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxSize(FromDIP(TEXT_WIDTH), FromDIP(360)), wxVSCROLL);
    m_table_panel->SetScrollRate(0, FromDIP(10));
    m_table_panel->SetBackgroundColour(*wxWHITE);
    m_table = new wxFlexGridSizer(6, FromDIP(4), FromDIP(10));
    m_table->AddGrowableCol(5, 1);
    m_table_panel->SetSizer(m_table);
    main->Add(m_table_panel, 1, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, border);

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    buttons->AddStretchSpacer();
    m_btn_ok = new Button(this, _L("Use these filaments"));
    m_btn_ok->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
    m_btn_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    buttons->Add(m_btn_ok, 0, wxRIGHT, FromDIP(8));
    m_btn_cancel = new Button(this, _L("Cancel"));
    m_btn_cancel->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
    m_btn_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    buttons->Add(m_btn_cancel, 0);
    main->Add(buttons, 0, wxEXPAND | wxALL, border);

    SetSizer(main);
    show_message(addresses.empty() ? _L("Enter the printer's address, then press Read.") : wxString());
    update_ok();
    SetMinSize(wxSize(FromDIP(TEXT_WIDTH) + 2 * border, -1));
    Fit();
    CenterOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
}

int MultiAceSyncDialog::ShowModal()
{
    if (!m_address->GetValue().IsEmpty())
        CallAfter([this]() { read(); });
    return DPIDialog::ShowModal();
}

std::string MultiAceSyncDialog::address() const
{
    // After a read: the address the table came from, even if the field was edited since.
    if (m_have_loadout && !m_read_address.empty())
        return m_read_address;
    std::string a = m_address->GetValue().ToUTF8().data();
    boost::trim(a);
    return a;
}

std::vector<bool> MultiAceSyncDialog::take() const
{
    std::vector<bool> out(m_checks.size(), false);
    for (size_t i = 0; i < m_checks.size(); ++i)
        out[i] = m_checks[i] != nullptr && m_checks[i]->GetValue();
    return out;
}

void MultiAceSyncDialog::on_dpi_changed(const wxRect&)
{
    Fit();
    Refresh();
}

void MultiAceSyncDialog::show_message(const wxString& text)
{
    m_status->SetLabel(text);
    m_status->Wrap(FromDIP(TEXT_WIDTH));
    m_status->Show(!text.empty());
    Layout();
}

void MultiAceSyncDialog::update_ok()
{
    bool any = false;
    for (wxCheckBox* c : m_checks)
        any = any || (c != nullptr && c->GetValue());
    m_btn_ok->Enable(m_have_loadout && any);
}

void MultiAceSyncDialog::read()
{
    std::string a = m_address->GetValue().ToUTF8().data(); // as typed now, not the address of an earlier read
    boost::trim(a);
    const std::string origin = MultiAce::origin_of(a);
    if (a.empty()) {
        show_message(_L("Enter the printer's IP address or host name."));
        return;
    }
    if (origin.empty()) {
        show_message(_L("This is not an address EdgeSlicer can read from. Enter the printer's IP address or host name, for example 192.168.1.50."));
        return;
    }
    if (SnapmakerLan::is_cloud_host(SnapmakerLan::host_of(a))) {
        show_message(_L("This is a cloud address, not the printer. multiACE is reached on the local network: enter the printer's own IP address."));
        return;
    }

    MultiAce::ReadResult result;
    std::atomic<bool>    done { false };
    std::atomic<bool>    cancel { false };
    const MultiAce::Transport transport = MultiAce::http_transport();
    std::thread worker([&]() {
        try {
            result = MultiAce::read_loadout(origin, transport, [&cancel]() { return cancel.load(); });
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "multiACE read: " << e.what();
            result.outcome = MultiAce::ReadOutcome::NetworkError;
            result.error   = e.what();
        } catch (...) {
            result.outcome = MultiAce::ReadOutcome::NetworkError;
        }
        done = true;
    });
    bool aborted = false;
    {
        wxProgressDialog progress(_L("Read from multiACE"), _L("Reading the loaded spools from multiACE..."), 100, this,
                                  wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_SMOOTH | wxPD_CAN_ABORT);
        while (!done) {
            if (!progress.Pulse()) {
                cancel  = true;
                aborted = true;
                break;
            }
            wxMilliSleep(80);
        }
    }
    {
        wxBusyCursor busy;
        worker.join();
    }
    if (aborted || result.outcome == MultiAce::ReadOutcome::Cancelled)
        return;

    const wxString where  = wxString::FromUTF8(origin.c_str());
    const wxString detail = result.detail.empty() ? wxString() : " " + _L("multiACE says:") + " " + wxString::FromUTF8(result.detail.c_str());
    switch (result.outcome) {
    case MultiAce::ReadOutcome::Ok: break;
    case MultiAce::ReadOutcome::NormalMode:
        m_have_loadout = false;
        show_message(_L("multiACE is in normal mode, so it feeds no head. Switch it to multi or head mode in its web page, then read again."));
        show_loadout();
        return;
    case MultiAce::ReadOutcome::NoLoadout:
        m_have_loadout = false;
        show_message((result.version_answered ?
                          wxString::Format(_L("multiACE at %s is too old to report its spools. Update multiACE on the printer."), where) :
                          wxString::Format(_L("There is no multiACE at %s. Check the address, or install multiACE on the printer."), where)) +
                     detail);
        show_loadout();
        return;
    case MultiAce::ReadOutcome::NetworkError:
        m_have_loadout = false;
        show_message(wxString::Format(_L("Could not reach multiACE at %s. Check that the printer is on and on the same network as this computer."),
                                      where));
        show_loadout();
        return;
    case MultiAce::ReadOutcome::BadReply:
        m_have_loadout = false;
        show_message(wxString::Format(_L("multiACE at %s sent an answer EdgeSlicer cannot read."), where));
        show_loadout();
        return;
    case MultiAce::ReadOutcome::HttpError:
    case MultiAce::ReadOutcome::Cancelled:
        m_have_loadout = false;
        show_message(wxString::Format(_L("multiACE did not report its spools (HTTP %u)."), result.status) + detail);
        show_loadout();
        return;
    }

    m_loadout      = std::move(result.loadout);
    m_have_loadout = true;
    m_read_address = a;
    BOOST_LOG_TRIVIAL(info) << "multiACE read: mode " << m_loadout.mode << ", version " << m_loadout.version << ", "
                            << m_loadout.reliable_count() << " known spools, " << m_loadout.hint_count() << " hints";
    wxString msg;
    if (m_loadout.reliable_count() == 0 && m_loadout.hint_count() == 0)
        msg = _L("multiACE reports no loaded spools. Load or label the spools on the printer, then read again.");
    else if (m_loadout.hint_count() > 0)
        msg = _L("Hints are labels kept from an earlier print, not read from the spool. Tick one to use it anyway.");
    if (!m_loadout.state_read && m_loadout.reliable_count() > 0)
        msg += (msg.empty() ? wxString() : " ") + _L("multiACE did not send its full state, so no hints are shown.");
    show_message(msg);
    show_loadout();
}

wxString MultiAceSyncDialog::where_text(const MultiAce::ToolSlot& s) const
{
    const int b = m_loadout.display_index_base;
    if (s.kind == MultiAce::ToolSlot::Kind::Head)
        return wxString::Format(_L("Head %d"), s.head + b);
    return wxString::Format(_L("MMU %d, slot %d"), s.ace + b, s.slot + b);
}

wxString MultiAceSyncDialog::source_text(const MultiAce::ToolSlot& s) const
{
    using Src = MultiAce::ToolSlot::Source;
    if (!s.loaded) {
        if (s.kind == MultiAce::ToolSlot::Kind::Head)
            return _L("fed by multiACE, kept as in the project");
        return s.empty_reported ? _L("empty") : _L("nothing known, kept as in the project");
    }
    switch (s.source) {
    case Src::Rfid: return _L("RFID tag");
    case Src::Override: return _L("set on the printer");
    case Src::Known: return _L("known to multiACE");
    case Src::HandFed: return _L("hand-fed head");
    case Src::Derived: return _L("hint: earlier print");
    case Src::None: break;
    }
    return {};
}

void MultiAceSyncDialog::show_loadout()
{
    m_table_panel->Freeze();
    m_table->Clear(true);
    m_checks.assign(size_t(MultiAce::TOOL_COUNT), nullptr);
    if (m_have_loadout) {
        const int sw = FromDIP(16);
        for (const wxString& head : { wxString(), _L("Tool"), _L("Where"), wxString(), _L("Filament"), _L("Status / preset") }) {
            auto* t = new wxStaticText(m_table_panel, wxID_ANY, head);
            t->SetFont(wxGetApp().bold_font());
            m_table->Add(t, 0, wxALIGN_CENTER_VERTICAL);
        }
        for (const MultiAce::ToolSlot& s : m_loadout.tools) {
            wxWindow* check_cell = nullptr;
            if (s.loaded) {
                auto* c = new wxCheckBox(m_table_panel, wxID_ANY, wxEmptyString);
                c->SetValue(s.reliable());
                c->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { update_ok(); });
                m_checks[size_t(s.tool)] = c;
                check_cell               = c;
            } else {
                check_cell = new wxStaticText(m_table_panel, wxID_ANY, wxEmptyString);
            }
            m_table->Add(check_cell, 0, wxALIGN_CENTER_VERTICAL);
            m_table->Add(new wxStaticText(m_table_panel, wxID_ANY, wxString::Format("T%d", s.tool)), 0, wxALIGN_CENTER_VERTICAL);
            m_table->Add(new wxStaticText(m_table_panel, wxID_ANY, where_text(s)), 0, wxALIGN_CENTER_VERTICAL);
            if (s.loaded)
                m_table->Add(new wxStaticBitmap(m_table_panel, wxID_ANY, swatch(s.colour, sw)), 0, wxALIGN_CENTER_VERTICAL);
            else
                m_table->Add(sw, sw);
            wxString filament;
            if (s.loaded) {
                std::string name = s.material.empty() ? std::string("?") : s.material;
                if (!s.subtype.empty())
                    name += " " + s.subtype;
                if (!s.brand.empty())
                    name = s.brand + " " + name;
                filament = wxString::FromUTF8(name.c_str());
            }
            m_table->Add(new wxStaticText(m_table_panel, wxID_ANY, filament), 0, wxALIGN_CENTER_VERTICAL);
            wxString status = source_text(s);
            if (s.loaded) {
                const FilamentSyncMatch::Match m = MultiAce::match_slot_preset(m_candidates, s);
                status += " - " + (m.index >= 0 && size_t(m.index) < m_candidate_labels.size() ?
                                       wxString::FromUTF8(m_candidate_labels[size_t(m.index)].c_str()) :
                                       _L("no matching preset, keeps its preset"));
            }
            auto* st = new wxStaticText(m_table_panel, wxID_ANY, status);
            if (!s.loaded)
                st->SetForegroundColour(wxColour(144, 144, 144));
            m_table->Add(st, 0, wxALIGN_CENTER_VERTICAL);
        }
    }
    m_table_panel->FitInside();
    m_table_panel->Thaw();
    m_table_panel->Show(m_have_loadout);
    wxGetApp().UpdateDlgDarkUI(this);
    update_ok();
    Layout();
    Fit();
}

} // namespace GUI
} // namespace Slic3r
