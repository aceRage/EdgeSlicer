#include "MultiAceDevicePanel.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <thread>

#include <boost/algorithm/string/trim.hpp>
#include <boost/log/trivial.hpp>

#include <wx/combobox.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/utils.h>
#include <wx/webview.h>
#include <wx/wrapsizer.h>

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "U1Printers.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/WebView.hpp"

namespace Slic3r {
namespace GUI {

namespace {

constexpr long long REFRESH_MS = 10000; // the Device tab's cadence (the CANVAS card reads at most every 10 s too)

long long now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

wxString source_text(MultiAce::ToolSlot::Source s)
{
    switch (s) {
    case MultiAce::ToolSlot::Source::Rfid: return _L("RFID tag");
    case MultiAce::ToolSlot::Source::Override: return _L("set on the printer");
    case MultiAce::ToolSlot::Source::Known: return _L("known");
    case MultiAce::ToolSlot::Source::HandFed: return _L("fed by hand");
    case MultiAce::ToolSlot::Source::Derived: return _L("from an earlier print (not checked)");
    default: return wxString();
    }
}

wxString mode_text(const std::string& mode)
{
    if (mode == "multi")
        return _L("multi mode (slot N of every unit feeds head N)");
    if (mode == "head")
        return _L("head mode (one unit per head)");
    if (mode == "normal")
        return _L("normal mode (multiACE does not feed the heads)");
    return mode.empty() ? _L("mode not reported") : from_u8(mode);
}

wxColour page_colour() { return wxGetApp().get_window_default_clr(); }
wxColour text_colour() { return wxGetApp().get_label_clr_default(); }
wxColour card_colour() { return wxGetApp().dark_mode() ? wxColour(0x2b, 0x2b, 0x30) : wxColour(0xf4, 0xf4, 0xf6); }
wxColour frame_colour() { return wxGetApp().dark_mode() ? wxColour(0x6a, 0x6a, 0x70) : wxColour(0xaa, 0xaa, 0xaa); }
wxColour empty_colour() { return wxGetApp().dark_mode() ? wxColour(0x45, 0x45, 0x4a) : wxColour(0xeb, 0xeb, 0xeb); }
wxColour dim_text() { return wxGetApp().dark_mode() ? wxColour(0xa0, 0xa0, 0xa6) : wxColour(0x6b, 0x6b, 0x6b); }

// A colour swatch: `colour` ("#rrggbb", empty = no spool) in a thin frame; dashed look (light frame) for a hint.
wxWindow* make_swatch(wxWindow* parent, const std::string& colour, bool hint, int size)
{
    auto* frame = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(size + 2, size + 2));
    frame->SetBackgroundColour(hint ? empty_colour() : frame_colour());
    const int inset = hint ? 3 : 1;
    auto*     fill  = new wxPanel(frame, wxID_ANY, wxPoint(inset, inset), wxSize(size + 2 - 2 * inset, size + 2 - 2 * inset));
    wxColour  c     = colour.empty() ? empty_colour() : wxColour(from_u8(colour));
    fill->SetBackgroundColour(c.IsOk() ? c : empty_colour());
    return frame;
}

wxStaticText* make_text(wxWindow* parent, const wxString& text, const wxFont& font, bool dim = false)
{
    auto* t = new wxStaticText(parent, wxID_ANY, text);
    t->SetFont(font);
    t->SetForegroundColour(dim ? dim_text() : text_colour());
    return t;
}

void apply_preflight_colours(wxWindow* panel, wxStaticText* title, wxStaticText* placeholder)
{
    panel->SetBackgroundColour(page_colour());
    title->SetForegroundColour(text_colour());
    placeholder->SetForegroundColour(text_colour());
}

} // namespace

using namespace MultiAce;

// ---------------------------------------------------------------------------------------------------------------------
// MultiAceDevicePanel

MultiAceDevicePanel::MultiAceDevicePanel(wxWindow* parent, std::function<void(const std::string& origin)> open_preflight)
    : wxPanel(parent, wxID_ANY), m_open_preflight(std::move(open_preflight)), m_alive(std::make_shared<std::atomic<bool>>(true))
{
    auto* top    = new wxBoxSizer(wxVERTICAL);
    auto* header = new wxBoxSizer(wxHORIZONTAL);
    auto* title  = new wxStaticText(this, wxID_ANY, "multiACE");
    title->SetFont(::Label::Head_14);
    header->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(12));
    auto* address_label = new wxStaticText(this, wxID_ANY, _L("Printer address"));
    header->Add(address_label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    m_labels = { title, address_label };
    m_address = new wxComboBox(this, wxID_ANY, wxString(), wxDefaultPosition, wxSize(FromDIP(180), -1), wxArrayString(),
                               wxCB_DROPDOWN | wxTE_PROCESS_ENTER);
    m_address->SetToolTip(_L("The printer's IP address or host name, as in http://<printer>/multiace/. Only read requests are "
                             "sent: this tab never changes anything on the printer."));
    header->Add(m_address, 0, wxALIGN_CENTER_VERTICAL);
    header->AddStretchSpacer(1);
    m_btn_refresh = new ::Button(this, _L("Refresh"));
    m_btn_refresh->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_btn_refresh->SetToolTip(_L("Read the units, slots and heads from multiACE again"));
    m_btn_preflight = new ::Button(this, _L("Open preflight"));
    m_btn_preflight->SetStyle(ButtonStyle::Confirm, ButtonType::Window);
    m_btn_preflight->SetToolTip(_L("Open multiACE's preflight in the next tab: check the filament swaps and start the print there. "
                                   "Opening it picks up the file waiting in the inbox."));
    header->Add(m_btn_refresh, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    header->Add(m_btn_preflight, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    top->Add(header, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));

    m_inbox_text = new wxStaticText(this, wxID_ANY, wxString());
    m_inbox_text->SetFont(::Label::Head_13);
    top->Add(m_inbox_text, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));
    m_status = new wxStaticText(this, wxID_ANY, wxString());
    m_status->SetFont(::Label::Body_12);
    top->Add(m_status, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(4));

    m_body = new wxScrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
    m_body->SetScrollRate(0, FromDIP(10));
    m_body->SetSizer(new wxBoxSizer(wxVERTICAL));
    top->Add(m_body, 1, wxEXPAND | wxALL, FromDIP(10));
    SetSizer(top);

    m_btn_refresh->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { refresh(false); });
    m_btn_preflight->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        on_address_changed(true);
        if (m_origin.empty()) {
            set_status(_L("Enter the printer's address first."));
            return;
        }
        if (m_open_preflight)
            m_open_preflight(m_origin);
    });
    // The person's own choice of address is remembered; the one filled in from the candidates is not.
    m_address->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { on_address_changed(true); });
    m_address->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { on_address_changed(true); });
    m_address->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) {
        e.Skip();
        on_address_changed(true);
    });

    m_timer.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { refresh(false); }, m_timer.GetId());
    apply_colours();
    set_status(_L("Not read yet."));
}

void MultiAceDevicePanel::apply_colours()
{
    SetBackgroundColour(page_colour());
    m_body->SetBackgroundColour(page_colour());
    for (wxStaticText* t : m_labels)
        t->SetForegroundColour(text_colour());
    m_status->SetForegroundColour(text_colour());
    wxGetApp().UpdateDarkUI(m_address);
}

MultiAceDevicePanel::~MultiAceDevicePanel()
{
    *m_alive = false; // a read still running posts into nothing
    m_timer.Stop();
}

void MultiAceDevicePanel::set_addresses(const std::vector<std::string>& addresses)
{
    const std::string key     = U1Printers::multiace_host_key();
    const wxString    current = key == m_host_key ? m_address->GetValue() : wxString();
    m_host_key                = key;
    m_address->Clear();
    for (const std::string& a : addresses)
        m_address->Append(from_u8(a));
    if (!current.IsEmpty())
        m_address->SetValue(current); // what the person had (or typed) stays
    else if (!addresses.empty())
        m_address->SetValue(from_u8(addresses.front()));
    on_address_changed(false);
}

std::string MultiAceDevicePanel::origin() const { return m_origin; }

void MultiAceDevicePanel::on_address_changed(bool remember)
{
    std::string typed = into_u8(m_address->GetValue());
    boost::trim(typed);
    const std::string next = origin_of(typed);
    if (next == m_origin)
        return;
    m_origin = next;
    ++m_generation; // an answer for the previous address is dropped
    m_busy            = false;
    m_last_started_ms = 0;
    m_have_view       = false;
    m_inbox           = InboxStatus();
    m_signature.clear();
    m_btn_refresh->Enable(true);
    rebuild();
    if (remember && !typed.empty() && !m_origin.empty())
        if (AppConfig* cfg = wxGetApp().app_config)
            cfg->set("multiace", U1Printers::multiace_host_key(), typed); // the same address Send to multiACE and Read from multiACE start with
    set_status(m_origin.empty() ? _L("Enter the printer's address (IP or host name) to read multiACE.") : _L("Not read yet."));
    if (m_active && !m_origin.empty())
        refresh(false);
}

void MultiAceDevicePanel::activate()
{
    m_active = true;
    refresh(true);
    m_timer.Start(int(REFRESH_MS));
}

void MultiAceDevicePanel::deactivate()
{
    m_active = false;
    m_timer.Stop();
}

void MultiAceDevicePanel::refresh(bool throttled)
{
    if (m_origin.empty() || m_busy)
        return;
    const long long now = now_ms();
    if (throttled && m_last_started_ms != 0 && now - m_last_started_ms < REFRESH_MS)
        return;
    m_busy            = true;
    m_last_started_ms = now;
    m_btn_refresh->Enable(false);
    if (!m_have_view)
        set_status(_L("Reading multiACE on the printer..."));
    const int                          generation = m_generation;
    const std::string                  origin     = m_origin;
    std::shared_ptr<std::atomic<bool>> alive      = m_alive;
    // Detached: it holds only its own copies and is bounded by the requests' timeouts. The answer comes back on the GUI
    // thread and is dropped when the panel is gone or the address changed meanwhile.
    std::thread([this, generation, origin, alive] {
        DeviceRead r;
        try {
            r = read_device(origin, http_transport(), [alive]() { return !*alive; });
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "multiACE device read: " << e.what();
            r.read.outcome = ReadOutcome::NetworkError;
            r.read.error   = e.what();
        } catch (...) {
            r.read.outcome = ReadOutcome::NetworkError;
        }
        if (wxTheApp != nullptr)
            wxTheApp->CallAfter([this, generation, alive, r] {
                if (*alive)
                    on_result(generation, r);
            });
    }).detach();
}

void MultiAceDevicePanel::on_result(int generation, const DeviceRead& result)
{
    if (generation != m_generation)
        return;
    m_busy = false;
    m_btn_refresh->Enable(true);
    const ReadResult& r        = result.read;
    const bool        had_view = m_have_view;
    m_inbox                    = result.inbox;
    const wxString where = from_u8(m_origin);
    switch (r.outcome) {
    case ReadOutcome::Ok:
    case ReadOutcome::NormalMode: {
        m_view      = make_view(r.loadout);
        m_have_view = true;
        const std::time_t now = std::time(nullptr);
        char              buf[16] {};
        std::strftime(buf, sizeof(buf), "%H:%M:%S", std::localtime(&now));
        wxString line = m_view.version.empty() ? wxString("multiACE") : format_wxstr(_L("multiACE %1%"), from_u8(m_view.version));
        line += " - " + mode_text(m_view.mode) + " - " + format_wxstr(_L("read at %1%"), from_u8(buf));
        set_status(line);
        break;
    }
    case ReadOutcome::NoLoadout:
        m_have_view = false;
        set_status(r.version_answered ?
                       _L("This multiACE is too old to report its spools (version 1.27 or newer is needed). Update multiACE.") :
                       format_wxstr(_L("No multiACE answered at %1%. Is multiACE installed on this printer?"), where));
        break;
    case ReadOutcome::NetworkError:
        // Keep the last view on screen: a printer that stops answering for a moment should not empty the tab.
        set_status(format_wxstr(_L("Could not reach multiACE at %1%. Check that the printer is on and on the same network."), where));
        break;
    case ReadOutcome::Cancelled: break;
    default:
        m_have_view = false;
        set_status(format_wxstr(_L("multiACE at %1% gave an answer EdgeSlicer could not read (HTTP %2%)."), where, r.status));
        break;
    }
    // The 10 s refresh redraws the cards only when something on them changed (no flicker, the scroll position stays).
    const std::string signature = m_have_view ? view_signature(m_view, m_inbox) : "none:" + std::to_string(int(m_inbox.kind));
    if (signature != m_signature || had_view != m_have_view) {
        m_signature = signature;
        rebuild();
    }
}

void MultiAceDevicePanel::set_status(const wxString& text)
{
    if (m_status) {
        m_status->SetLabel(text);
        m_status->Wrap(std::max(GetClientSize().GetWidth() - FromDIP(20), FromDIP(300)));
    }
}

void MultiAceDevicePanel::rebuild()
{
    // The inbox line: the first thing to see after a send.
    wxString inbox;
    switch (m_inbox.kind) {
    case InboxStatus::Kind::Waiting:
        inbox = m_inbox.name.empty() ? _L("A file is waiting for the preflight. Press Open preflight to check the swaps and start the print.") :
                                       format_wxstr(_L("Waiting for the preflight: %1%. Press Open preflight to check the swaps and start the "
                                                       "print."),
                                                    from_u8(m_inbox.name));
        break;
    case InboxStatus::Kind::Empty: inbox = _L("No file is waiting in the multiACE inbox."); break;
    case InboxStatus::Kind::NoInbox: inbox = _L("This multiACE has no slicer inbox: update multiACE to send files from EdgeSlicer."); break;
    default: break;
    }
    m_inbox_text->SetLabel(inbox);
    m_inbox_text->Show(!inbox.IsEmpty());
    m_inbox_text->SetForegroundColour(m_inbox.kind == InboxStatus::Kind::Waiting ? wxColour(0x00, 0x96, 0x88) : text_colour());
    m_btn_preflight->SetStyle(m_inbox.kind == InboxStatus::Kind::Waiting ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Window);

    m_body->Freeze();
    m_body->GetSizer()->Clear(true);
    if (m_have_view) {
        const int base   = m_view.display_index_base;
        const int swatch = FromDIP(20);

        // ---- heads ----
        auto* heads_title = make_text(m_body, _L("Heads"), ::Label::Head_13);
        m_body->GetSizer()->Add(heads_title, 0, wxBOTTOM, FromDIP(6));
        auto* heads = new wxWrapSizer(wxHORIZONTAL);
        for (const HeadRow& h : m_view.heads) {
            auto* card = new wxPanel(m_body, wxID_ANY);
            card->SetBackgroundColour(card_colour());
            auto* cs   = new wxBoxSizer(wxVERTICAL);
            wxString name = format_wxstr(_L("Head %1%"), display_index(h.head, base));
            if (h.nozzle > 0)
                name += wxString::Format("  %.2g mm", h.nozzle);
            cs->Add(make_text(card, name, ::Label::Head_12), 0, wxBOTTOM, FromDIP(2));
            wxString feed;
            switch (h.feed) {
            case HeadRow::Feed::AnyUnit: feed = format_wxstr(_L("slot %1% of any unit"), display_index(h.head, base)); break;
            case HeadRow::Feed::Unit: feed = format_wxstr(_L("unit %1%"), display_index(h.ace, base)); break;
            case HeadRow::Feed::SideFeeder: feed = _L("side feeder"); break;
            case HeadRow::Feed::HandFed: feed = _L("fed by hand"); break;
            case HeadRow::Feed::Stock: feed = _L("stock feed"); break;
            default: feed = _L("feed not reported"); break;
            }
            cs->Add(make_text(card, feed, ::Label::Body_12, true));
            auto* now = new wxBoxSizer(wxHORIZONTAL);
            const SlotCell* loaded = nullptr;
            for (const UnitCard& u : m_view.units)
                if (u.ace == h.loaded_ace)
                    for (const SlotCell& s : u.slots)
                        if (s.slot == h.loaded_slot)
                            loaded = &s;
            if (!h.material.empty() || !h.colour.empty()) {
                now->Add(make_swatch(card, h.colour, false, FromDIP(14)), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
                now->Add(make_text(card, from_u8(h.material), ::Label::Body_12), 0, wxALIGN_CENTER_VERTICAL);
            } else if (h.loaded_ace >= 0 && h.loaded_slot >= 0) {
                now->Add(make_swatch(card, loaded ? loaded->colour : std::string(), false, FromDIP(14)), 0,
                         wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
                now->Add(make_text(card,
                                   format_wxstr(_L("holds unit %1% slot %2%"), display_index(h.loaded_ace, base),
                                                display_index(h.loaded_slot, base)),
                                   ::Label::Body_12),
                         0, wxALIGN_CENTER_VERTICAL);
            }
            cs->Add(now, 0, wxTOP, FromDIP(2));
            auto* pad = new wxBoxSizer(wxVERTICAL);
            pad->Add(cs, 1, wxEXPAND | wxALL, FromDIP(8));
            card->SetSizer(pad);
            card->SetMinSize(wxSize(FromDIP(170), -1));
            heads->Add(card, 0, wxRIGHT | wxBOTTOM, FromDIP(8));
        }
        m_body->GetSizer()->Add(heads, 0, wxEXPAND | wxBOTTOM, FromDIP(10));

        // ---- units ----
        m_body->GetSizer()->Add(make_text(m_body, _L("Units"), ::Label::Head_13), 0, wxBOTTOM, FromDIP(6));
        if (m_view.units.empty())
            m_body->GetSizer()->Add(make_text(m_body, _L("multiACE reports no connected units."), ::Label::Body_12, true));
        auto* units = new wxWrapSizer(wxHORIZONTAL);
        for (const UnitCard& u : m_view.units) {
            auto* card = new wxPanel(m_body, wxID_ANY);
            card->SetBackgroundColour(card_colour());
            auto* cs   = new wxBoxSizer(wxVERTICAL);
            auto* head = new wxBoxSizer(wxHORIZONTAL);
            wxString unit_title = format_wxstr(_L("Unit %1%"), display_index(u.ace, base));
            if (!u.name.empty())
                unit_title += " (" + from_u8(u.name) + ")";
            head->Add(make_text(card, unit_title, ::Label::Head_12), 0,
                      wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
            wxString state = u.connected == 1 ? _L("connected") : u.connected == 0 ? _L("not connected") : wxString();
            if (u.humidity >= 0)
                state += (state.IsEmpty() ? "" : ", ") + format_wxstr(_L("humidity %1%%%"), int(u.humidity + 0.5));
            if (!u.dryer.empty())
                state += (state.IsEmpty() ? "" : ", ") + format_wxstr(_L("dryer %1%"), from_u8(u.dryer));
            head->Add(make_text(card, state, ::Label::Body_12, true), 0, wxALIGN_CENTER_VERTICAL);
            cs->Add(head, 0, wxBOTTOM, FromDIP(6));
            for (const SlotCell& s : u.slots) {
                auto* row = new wxBoxSizer(wxHORIZONTAL);
                const bool has = s.state == SlotCell::State::Loaded || s.state == SlotCell::State::Hint;
                auto* sw = make_swatch(card, has ? s.colour : std::string(), s.state == SlotCell::State::Hint, swatch);
                row->Add(sw, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
                auto*    text  = new wxBoxSizer(wxVERTICAL);
                wxString line1 = format_wxstr(_L("Slot %1%"), display_index(s.slot, base)) + "  ";
                if (has)
                    line1 += s.material.empty() ? _L("unknown material") : from_u8(s.material);
                else if (s.state == SlotCell::State::Empty)
                    line1 += _L("empty");
                else
                    line1 += _L("nothing reported");
                line1 += wxString::Format("  (T%d)", s.tool);
                text->Add(make_text(card, line1, has ? ::Label::Head_12 : ::Label::Body_12));
                wxString line2;
                if (!s.brand.empty())
                    line2 = from_u8(s.brand);
                if (!s.subtype.empty())
                    line2 += (line2.IsEmpty() ? "" : " ") + from_u8(s.subtype);
                if (has && s.source != ToolSlot::Source::None)
                    line2 += (line2.IsEmpty() ? "" : " - ") + source_text(s.source);
                if (!s.status.empty() && s.state != SlotCell::State::Empty)
                    line2 += (line2.IsEmpty() ? "" : " - ") + from_u8(s.status);
                if (!line2.IsEmpty())
                    text->Add(make_text(card, line2, ::Label::Body_10, true));
                row->Add(text, 0, wxALIGN_CENTER_VERTICAL);
                wxString tip = format_wxstr(_L("Unit %1% slot %2% = tool T%3% in the multiACE profile"), display_index(s.ace, base),
                                            display_index(s.slot, base), s.tool);
                if (has && !s.colour.empty())
                    tip += "\n" + from_u8(s.colour);
                sw->SetToolTip(tip);
                cs->Add(row, 0, wxBOTTOM, FromDIP(4));
            }
            auto* pad = new wxBoxSizer(wxVERTICAL);
            pad->Add(cs, 1, wxEXPAND | wxALL, FromDIP(8));
            card->SetSizer(pad);
            card->SetMinSize(wxSize(FromDIP(230), -1));
            units->Add(card, 0, wxRIGHT | wxBOTTOM, FromDIP(8));
        }
        m_body->GetSizer()->Add(units, 0, wxEXPAND);
    }
    m_body->Thaw();
    m_body->FitInside();
    m_body->Layout();
    Layout();
}

void MultiAceDevicePanel::sys_color_changed()
{
    m_btn_refresh->Rescale();
    m_btn_preflight->Rescale();
    apply_colours();
    rebuild(); // the cards take the theme's colours
    Refresh();
}

void MultiAceDevicePanel::msw_rescale() { sys_color_changed(); }

// ---------------------------------------------------------------------------------------------------------------------
// MultiAcePreflightPanel

MultiAcePreflightPanel::MultiAcePreflightPanel(wxWindow* parent) : wxPanel(parent, wxID_ANY)
{
    auto* top = new wxBoxSizer(wxVERTICAL);
    auto* bar = new wxBoxSizer(wxHORIZONTAL);
    m_title   = new wxStaticText(this, wxID_ANY, _L("multiACE preflight"));
    m_title->SetFont(::Label::Head_13);
    bar->Add(m_title, 1, wxALIGN_CENTER_VERTICAL);
    m_btn_reload = new ::Button(this, _L("Reload"));
    m_btn_reload->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_btn_reload->SetToolTip(_L("Load the preflight page again"));
    m_btn_browser = new ::Button(this, _L("Open in browser"));
    m_btn_browser->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_btn_browser->SetToolTip(_L("Open the same page in your web browser"));
    bar->Add(m_btn_reload, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    bar->Add(m_btn_browser, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    top->Add(bar, 0, wxEXPAND | wxALL, FromDIP(6));
    m_placeholder = new wxStaticText(this, wxID_ANY,
                                     _L("multiACE's preflight opens here after Send to multiACE, or with Open preflight on the multiACE "
                                        "tab. There multiACE matches the filaments to the loaded spools, plans the swaps and starts "
                                        "the print once you confirm it."));
    top->Add(m_placeholder, 0, wxEXPAND | wxALL, FromDIP(16));
    SetSizer(top);
    apply_preflight_colours(this, m_title, m_placeholder);
    m_btn_reload->Enable(false);
    m_btn_browser->Enable(false);

    m_btn_reload->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (m_view != nullptr && !m_url.empty())
            m_view->LoadURL(from_u8(m_url));
    });
    m_btn_browser->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!m_url.empty())
            Slic3r::GUI::launch_default_browser(from_u8(m_url));
    });
}

MultiAcePreflightPanel::~MultiAcePreflightPanel() = default;

void MultiAcePreflightPanel::open(const std::string& page_url)
{
    if (page_url.empty())
        return;
    m_url = page_url;
    m_title->SetLabel(format_wxstr(_L("multiACE preflight - %1%"), from_u8(page_url)));
    if (m_view == nullptr) {
        // No script channel to the app: the page is the printer's, not ours.
        m_view = WebView::CreateWebView(this, from_u8(page_url), "SM-Slicer", false);
        if (m_view == nullptr) {
            BOOST_LOG_TRIVIAL(error) << "multiACE preflight: could not create a web view, opening the browser";
            Slic3r::GUI::launch_default_browser(from_u8(page_url));
            return;
        }
        // A theme change must not reload it: that would ask the inbox again.
        WebView::SetReloadOnThemeChange(m_view, false);
        m_view->Bind(wxEVT_WEBVIEW_NEWWINDOW, &MultiAcePreflightPanel::on_new_window, this);
        GetSizer()->Add(m_view, 1, wxEXPAND);
    } else {
        m_view->LoadURL(from_u8(page_url));
    }
    m_placeholder->Hide();
    m_btn_reload->Enable(true);
    m_btn_browser->Enable(true);
    Layout();
}

void MultiAcePreflightPanel::on_new_window(wxWebViewEvent& evt)
{
    // A link to another multiACE page stays here; anything else goes to the browser.
    const std::string url    = into_u8(evt.GetURL());
    const std::string origin = origin_of(m_url);
    if (!origin.empty() && url.rfind(origin + "/", 0) == 0 && m_view != nullptr)
        m_view->LoadURL(evt.GetURL());
    else if (!url.empty())
        Slic3r::GUI::launch_default_browser(evt.GetURL());
}

void MultiAcePreflightPanel::sys_color_changed()
{
    apply_preflight_colours(this, m_title, m_placeholder);
    m_btn_reload->Rescale();
    m_btn_browser->Rescale();
    Refresh();
}

void MultiAcePreflightPanel::msw_rescale() { sys_color_changed(); }

} // namespace GUI
} // namespace Slic3r
