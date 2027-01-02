#include "U1LanSend.hpp"

#include "GcodeArchive.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "PartPlate.hpp"
#include "PrintHostDevicesDialog.hpp"
#include "Plater.hpp"
#include "U1AccountSend.hpp"
#include "Widgets/Button.hpp"
#include "../Utils/WorkListPage.hpp"
#include "format.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ToolSlots.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/log/trivial.hpp>

#include <wx/checkbox.h>
#include <wx/combobox.h>
#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#include <algorithm>
#include <thread>

namespace fs = boost::filesystem;
using nlohmann::json;

namespace Slic3r {
namespace GUI {
namespace U1LanSend {

using SnapmakerLan::U1Check;

static wxString busy_text(const std::string& name, const SnapmakerLan::Status& st)
{
    return st.state == "paused" ? format_wxstr(_L("\"%1%\" is paused in a print (%2%)."), from_u8(name), from_u8(st.filename)) :
                                  format_wxstr(_L("\"%1%\" is printing (%2%)."), from_u8(name), from_u8(st.filename));
}

wxString fault_text(const SnapmakerLan::MapFault& fault, const std::vector<SnapmakerLan::FileFilament>& filaments,
                    const std::vector<SnapmakerLan::Toolhead>& heads)
{
    using Kind = SnapmakerLan::MapFault::Kind;
    const int filament = fault.filament + 1, head = fault.toolhead + 1;
    switch (fault.kind) {
    case Kind::Unmapped: return format_wxstr(_L("Filament %1% has no toolhead."), filament);
    case Kind::NoSuchToolhead: return format_wxstr(_L("Filament %1% is set to toolhead %2%, which this printer does not have."), filament, head);
    case Kind::Empty: return format_wxstr(_L("Filament %1% is set to toolhead %2%, which is empty."), filament, head);
    case Kind::Nozzle: break;
    }
    const SnapmakerLan::FileFilament& f = filaments[size_t(fault.filament)];
    const SnapmakerLan::Toolhead&     h = heads[size_t(fault.toolhead)];
    if (f.nozzle > 0 && h.nozzle > 0 && !same_nozzle_diameter(f.nozzle, h.nozzle))
        return format_wxstr(_L("Filament %1% was sliced for a %2% mm nozzle, but toolhead %3% has a %4% mm nozzle."), filament,
                            from_u8(format_diameter_to_str(f.nozzle)), head, from_u8(format_diameter_to_str(h.nozzle)));
    return format_wxstr(_L("Filament %1% was sliced for a High Flow nozzle, but toolhead %2% has a Standard one."), filament, head);
}

std::string refusal_now(const SnapmakerLan::Device& printer, bool print, bool* there)
{
    if (there)
        *there = false;
    const std::string    address = SnapmakerLan::address_of(printer);
    SnapmakerLan::Device found;
    std::string          detail;
    switch (SnapmakerLan::identify_u1(address, printer.id, found, detail)) {
    case U1Check::Ok: break;
    case U1Check::OtherU1:
        return into_u8(format_wxstr(_L("The printer at %1% is not \"%2%\" any more: another U1 (\"%3%\") answers there. Correct the address in "
                                       "the Devices window."),
                                    from_u8(address), from_u8(printer.name), from_u8(detail)));
    case U1Check::NotU1:
        return into_u8(format_wxstr(_L("The device at %1% is not \"%2%\" any more: it does not answer as a Snapmaker U1. Correct the address in "
                                       "the Devices window."),
                                    from_u8(address), from_u8(printer.name)));
    default:
        return into_u8(format_wxstr(_L("\"%1%\" does not answer at %2%. Check that it is switched on and on the same network."),
                                    from_u8(printer.name), from_u8(address)));
    }
    if (there)
        *there = true;
    const SnapmakerLan::Status st = SnapmakerLan::status_now(printer);
    if (st.login_required)
        return into_u8(format_wxstr(_L("\"%1%\" asks for a login, so nothing can be sent to it by its IP address."), from_u8(printer.name)));
    if (!print)
        return "";
    // A reading kept from before (Presence) does not say what it is doing now.
    if (!st.online || st.state.empty() || st.age_ms < 0 || st.age_ms > 1000)
        return into_u8(format_wxstr(_L("\"%1%\" does not say what it is doing, so no print is started on it."), from_u8(printer.name)));
    return st.printing() ? into_u8(busy_text(printer.name, st)) : std::string();
}

Look look_at(const SnapmakerLan::Device& printer, std::vector<SnapmakerLan::FileFilament> filaments, const std::string& gcode_path)
{
    Look look;
    look.filaments = std::move(filaments);
    look.refusal   = refusal_now(printer, false, &look.there);
    if (!look.refusal.empty())
        return look;
    look.status = SnapmakerLan::status(printer); // refusal_now() has just asked
    look.heads  = SnapmakerLan::toolheads(printer);
    SnapmakerLan::apply_sliced_nozzles(look.filaments, look.heads, WorkListPage::read_file_meta(gcode_path));
    look.mapping = SnapmakerLan::auto_match(look.filaments, look.heads);
    return look;
}

std::string gate_text(const std::string& name)
{
    return into_u8(format_wxstr(_L("A print is already being sent to \"%1%\"."), from_u8(name)));
}

std::string check(RemoteSend::Prepared& p)
{
    const bool print = p.mode == "print";
    if (const std::string why = refusal_now(p.lan, print); !why.empty())
        return why;
    if (!print)
        return "";
    // What the toolheads hold now, not what the dialog read.
    p.toolheads = SnapmakerLan::toolheads(p.lan);
    if (p.toolheads.empty())
        return into_u8(format_wxstr(_L("\"%1%\" did not report its toolheads."), from_u8(p.printer_name)));
    SnapmakerLan::apply_sliced_nozzles(p.file_filaments, p.toolheads, WorkListPage::read_file_meta(p.upload.source_path.string()));
    const std::vector<SnapmakerLan::MapFault> faults = SnapmakerLan::mapping_faults(p.file_filaments, p.mapping, p.toolheads);
    if (!faults.empty())
        return into_u8(fault_text(faults.front(), p.file_filaments, p.toolheads));
    // The upload takes its time: the same questions once more, with the start the next thing the printer hears.
    p.before_start = [printer = p.lan]() {
        const std::string why = refusal_now(printer, true);
        return why.empty() ? why : why + " " + into_u8(_L("The file was uploaded, but the print was not started."));
    };
    return "";
}

RemoteSend::Sink for_person(RemoteSend::Sink sink, const std::string& name)
{
    auto done = sink.done;
    sink.done = [done, name](bool ok, const std::string& error, const json& result) {
        // The archive's record was made when the file had arrived: a print that did not start is an upload.
        if (!ok && result.contains("archived") && result["archived"].is_string())
            GcodeArchive::set_mode(result["archived"].get<std::string>(), "upload");
        if (!ok && result.value("gate", false))
            done(ok, gate_text(name) + " " + into_u8(_L("Nothing was sent.")), result);
        else if (!ok && result.value("start_in_doubt", false))
            done(ok, into_u8(format_wxstr(_L("\"%1%\" did not confirm the start of the print. Look at the printer before sending again: it may "
                                             "have taken the file."), from_u8(name))), result);
        else
            done(ok, error, result);
    };
    return sink;
}

void run(std::shared_ptr<RemoteSend::Prepared> p, std::function<bool()> cancelled, RemoteSend::Sink sink, const std::function<void()>& accepted)
{
    auto stopped = [cancelled]() { return cancelled && cancelled(); };
    // RemoteSend takes the gate for the transfer; asked here as well, so that the reason is the send and not what the
    // printer does because of it.
    const std::string why = U1SendGate::held(p->lan.id) ? gate_text(p->printer_name) : check(*p);
    if (!why.empty()) {
        sink.done(false, why + " " + into_u8(_L("Nothing was sent.")), json::object());
        return;
    }
    if (stopped()) {
        sink.done(false, "", json::object());
        return;
    }
    if (accepted)
        accepted();
    p->cancelled = stopped;
    RemoteSend::run_on_lan(p, for_person(std::move(sink), p->printer_name));
}

bool Host::test(wxString& msg) const
{
    const std::string why = refusal_now(m_job->lan, false);
    msg                   = from_u8(why);
    return why.empty();
}

wxString Host::get_test_ok_msg() const { return format_wxstr(_L("\"%1%\" answers."), from_u8(m_job->printer_name)); }

wxString Host::get_test_failed_msg(wxString& msg) const { return msg; }

std::string Host::get_host() const { return SnapmakerLan::address_of(m_job->lan); }

bool Host::upload(PrintHostUpload data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn) const
{
    m_on_printer                = false;
    m_job->upload.source_path   = data.source_path;
    m_job->lan_filename         = data.upload_path.filename().string(); // never a folder
    m_job->archive_meta.file_name = m_job->lan_filename;

    static const std::string no_body;
    int                      percent = 0;
    bool                     stop    = false;
    auto report = [&](int pct) {
        if (!stop) {
            percent = pct;
            progress_fn(Http::Progress(0, 0, 100, size_t(pct), no_body), stop);
        }
        return stop;
    };
    bool             ok = false;
    std::string      error;
    RemoteSend::Sink sink;
    sink.progress = [&](int pct, const std::string&) { report(std::clamp(pct, 0, 99)); }; // 100 is the queue's own
    sink.done     = [&](bool good, const std::string& why, const json& result) {
        ok           = good;
        error        = why;
        m_on_printer = !good && result.value("uploaded", false);
    };
    transfer([&]() { return report(percent); }, sink);
    if (ok)
        return true;
    if (stop) {
        // As Http reports a request that was cancelled.
        bool cancelled = true;
        progress_fn(Http::Progress(0, 0, 100, size_t(percent), no_body), cancelled);
        return false;
    }
    BOOST_LOG_TRIVIAL(warning) << "U1LanSend: the " << m_job->mode << " failed" << (m_on_printer ? " with the file on the printer" : "");
    error_fn(from_u8(error));
    return false;
}

} // namespace U1LanSend

// ------------------------------------------------------------ the dialog ----

static const char* const PATH_KEY = "printhost_path"; // PrintHostSendDialog's folder on the host; a U1 has none here

U1LanSendDialog::U1LanSendDialog(const fs::path& file_name, std::vector<U1Printers::Row> rows, Start start, int plate, bool all_plates)
    : PrintHostSendDialog(file_name, PrintHostPostUploadAction::StartPrint, {}, {}, {}, true)
    , m_rows(std::move(rows))
    , m_start(std::move(start))
    , m_plate(plate)
    , m_all_plates(all_plates)
    , m_plate_filaments_u1(RemoteSend::plate_filaments(plate))
{
    m_filaments     = m_plate_filaments_u1;
    const int first = U1Printers::preselect(m_rows, m_start.pick, m_start.last_sent, &m_by_presence);
    set_devices("", devices(), first < 0 ? std::string() : m_rows[size_t(first)].id);
    std::vector<SendPlateFilament> filaments;
    for (const SnapmakerLan::FileFilament& f : m_filaments) {
        SendPlateFilament r;
        r.index  = f.index;
        r.type   = f.type;
        r.colour = f.color;
        r.used   = f.used;
        filaments.push_back(std::move(r));
    }
    set_plate_filaments(std::move(filaments));
}

// The base dialog's list: one entry per row, and one that stands for "none yet" without any.
std::vector<PrintHostDevices::Device> U1LanSendDialog::devices() const
{
    std::vector<PrintHostDevices::Device> out;
    for (const U1Printers::Row& r : m_rows) {
        PrintHostDevices::Device d;
        d.id        = r.id;
        d.alias     = r.name;
        d.address   = r.ways & U1Printers::WAY_LAN ? SnapmakerLan::address_of(r.lan) : std::string();
        d.host_type = "moonraker";
        out.push_back(std::move(d));
    }
    if (out.empty())
        out.emplace_back();
    return out;
}

U1LanSendDialog::~U1LanSendDialog() { m_reading.reset(); } // an answer still on its way finds nobody

void U1LanSendDialog::init()
{
    if (m_all_plates)
        content_sizer->Add(new wxStaticText(this, wxID_ANY, _L("Only the current plate is sent.")), 0, wxBOTTOM, VERT_SPACING);
    PrintHostSendDialog::init();
    const wxString name = txt_filename->GetValue();
    if (name.Find('/', true) != wxNOT_FOUND)
        txt_filename->SetValue(name.AfterLast('/'));
    m_sign_in.Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (SnapmakerAccount::current()) {
            m_sign_in.Stop();
            read_account();
        }
    });
    update_buttons();
    ask_who_is_online();
    read_account();
}

const U1Printers::Row* U1LanSendDialog::picked() const
{
    return m_device_sel >= 0 && m_device_sel < (int) m_rows.size() ? &m_rows[size_t(m_device_sel)] : nullptr;
}

SnapmakerLan::PrintPreferences U1LanSendDialog::preferences() const
{
    SnapmakerLan::PrintPreferences p;
    if (picked() != nullptr && m_options_panel != nullptr && post_action() == PrintHostPostUploadAction::StartPrint) {
        p.bed_level      = m_check_level->GetValue();
        p.flow_calibrate = m_check_flow->GetValue();
        p.time_lapse     = m_check_time_lapse->GetValue();
    }
    return p;
}

wxArrayString U1LanSendDialog::device_labels() const
{
    wxArrayString out;
    for (const std::string& l : U1Printers::labels(m_rows))
        out.Add(from_u8(l));
    if (out.empty())
        out.Add(wxEmptyString);
    return out;
}

static Button* small_button(wxWindow* parent, const wxString& label, std::function<void()> action)
{
    auto* button = new Button(parent, label);
    button->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    button->Bind(wxEVT_BUTTON, [action](wxCommandEvent&) { action(); });
    button->Hide();
    return button;
}

void U1LanSendDialog::add_below_devices()
{
    show_list();
    m_way_line = new wxStaticText(this, wxID_ANY, wxEmptyString);
    content_sizer->Add(m_way_line, 0, wxBOTTOM, VERT_SPACING);
    m_account_line = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_account_line->Hide();
    content_sizer->Add(m_account_line, 0, wxBOTTOM, VERT_SPACING);
    m_log_in      = small_button(this, _L("Log in"), [this]() { log_in(); });
    m_add_address = small_button(this, _L("Add by IP address"), [this]() { add_by_address(); });
    m_ask_account = small_button(this, _L("Try again"), [this]() { read_account(); });
    auto* row     = new wxBoxSizer(wxHORIZONTAL);
    for (Button* b : { m_log_in, m_add_address, m_ask_account })
        row->Add(b, 0, wxRIGHT, FromDIP(8));
    content_sizer->Add(row, 0, wxBOTTOM, VERT_SPACING);
}

// One printer and nothing else to pick: the line below says where the plate goes.
void U1LanSendDialog::show_list()
{
    m_label_devices->Show(m_rows.size() > 1);
    m_combo_devices->Show(m_rows.size() > 1);
}

void U1LanSendDialog::add_below_device_note()
{
    m_retry   = small_button(this, _L("Try again"), [this]() { refresh_device_status(); });
    m_instead = small_button(this, _L("Send through the Snapmaker account instead"), [this]() {
        // For this printer and this send: another pick, or "Try again", takes it back.
        m_by_presence = false;
        m_touched     = true;
        read_printer(U1Printers::AccountUse::PersonChose);
    });
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    for (Button* b : { m_retry, m_instead })
        row->Add(b, 0, wxRIGHT, FromDIP(8));
    content_sizer->Add(row, 0, wxBOTTOM, VERT_SPACING);
}

void U1LanSendDialog::add_print_options()
{
    // Never remembered: each of them costs time or plastic, and is meant for the print at hand.
    m_options_panel = new wxPanel(this, wxID_ANY);
    auto* sizer     = new wxBoxSizer(wxVERTICAL);
    sizer->Add(new wxStaticText(m_options_panel, wxID_ANY, _L("Print Preferences") + ":"), 0, wxBOTTOM, FromDIP(4));
    auto add = [this, sizer](const wxString& label, const wxString& tip) {
        auto* box = new wxCheckBox(m_options_panel, wxID_ANY, label);
        box->SetToolTip(tip);
        sizer->Add(box, 0, wxBOTTOM, FromDIP(4));
        return box;
    };
    m_check_level      = add(_L("Auto Leveling"), _L("The printer measures the bed before this print."));
    m_check_flow       = add(_L("Flow Calibration"), _L("The printer calibrates the flow of the toolheads this print uses before it starts."));
    m_check_time_lapse = add(_L("Time-lapse"), _L("The printer records a time-lapse of this print with its camera."));
    m_options_panel->SetSizer(sizer);
    m_options_panel->Show(picked() != nullptr);
    content_sizer->Add(m_options_panel, 0, wxEXPAND | wxBOTTOM, VERT_SPACING);
    if (!m_start.snapmakers_dialog)
        return;
    const wxString where = m_start.page_printer.empty() ?
                               _L("Snapmaker's print dialog prints to the printer that the Device tab shows, not to the one picked here.") :
                               format_wxstr(_L("Snapmaker's print dialog prints to the printer that the Device tab shows (\"%1%\"), not to the one picked here."),
                                            from_u8(m_start.page_printer));
    auto* text = new wxStaticText(this, wxID_ANY, where);
    text->Wrap(note_wrap_width());
    content_sizer->Add(text, 0, wxBOTTOM, FromDIP(4));
    Button* theirs = small_button(this, _L("Snapmaker's print dialog"), [this]() {
        // What "Upload and Print" checks of the file name, and then theirs opens.
        m_snapmakers_dialog = true;
        wxCommandEvent click(wxEVT_BUTTON, wxID_YES);
        if (Button* print = get_button(wxID_YES))
            print->GetEventHandler()->ProcessEvent(click);
        if (GetReturnCode() != wxID_OK)
            m_snapmakers_dialog = false;
    });
    theirs->Show();
    content_sizer->Add(theirs, 0, wxBOTTOM, VERT_SPACING);
}

void U1LanSendDialog::EndModal(int ret)
{
    // The printer the list names is the one that was read, or nothing goes out.
    if (ret != wxID_CANCEL && !m_snapmakers_dialog && m_combo_devices->GetSelection() != m_device_sel) {
        m_device_sel = m_combo_devices->GetSelection();
        refresh_device_status();
        return;
    }
    const U1Printers::Row* row = picked();
    if (ret == wxID_OK && !m_snapmakers_dialog && row != nullptr && U1SendGate::held(row->serial)) {
        MessageDialog(this, from_u8(U1LanSend::gate_text(row->name)), _L("Nothing was sent."), wxOK | wxICON_WARNING).ShowModal();
        return; // the dialog stays
    }
    if (ret != wxID_CANCEL)
        set_send_enabled(false); // one click, one send
    AppConfig*        config = wxGetApp().app_config;
    const std::string folder = config->get("recent", PATH_KEY);
    PrintHostSendDialog::EndModal(ret);
    config->set("recent", PATH_KEY, folder);
}

std::vector<int> U1LanSendDialog::toolheads() const
{
    std::vector<int>       out(m_filaments.size(), -1);
    const std::vector<int> positions = mapping_choice_positions();
    for (size_t i = 0; i < positions.size() && i < m_mapping_filament.size(); ++i)
        if (positions[i] >= 0 && positions[i] < (int) m_heads.size() && m_mapping_filament[i] >= 0 && m_mapping_filament[i] < (int) out.size())
            out[size_t(m_mapping_filament[i])] = m_heads[size_t(positions[i])].index;
    return out;
}

// The person picked a printer, or asked again.
void U1LanSendDialog::refresh_device_status()
{
    if (m_started) {
        m_by_presence = false;
        m_touched     = true;
    }
    read_printer(U1Printers::AccountUse::No);
}

// The picked printer, asked on a worker that knows nothing of this window: what it finds comes back on the GUI thread, and
// counts only while the dialog is open and no other printer was picked since.
void U1LanSendDialog::read_printer(U1Printers::AccountUse use)
{
    m_started       = true;
    m_device_status = PrintHostDevices::Status();
    m_filaments     = m_plate_filaments_u1;
    m_heads.clear();
    m_auto.clear();
    m_answered = m_ready = m_through_account = false;
    m_retry->Hide();
    m_instead->Hide();

    const U1Printers::Row* row = picked();
    if (m_options_panel)
        m_options_panel->Show(row != nullptr);
    if (row == nullptr) {
        m_reading->cancel();
        SetTitle(_L("Send to a Snapmaker U1"));
        m_way_line->Hide();
        m_probe_pending = false;
        apply_device_status();
        update_buttons();
        return;
    }
    const SnapmakerLan::Device printer = row->lan;
    const bool                 lan     = row->ways & U1Printers::WAY_LAN;
    show_way(!lan);
    m_probe_pending = true;
    m_device_note->SetLabel(_L("Checking printer..."));
    m_device_note->Wrap(note_wrap_width());
    m_device_note->Show(true);
    rebuild_mapping_rows();
    rebuild_vendor_options();
    update_mapping_enabled();
    fit_again();

    std::string gcode_path;
    if (PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(m_plate))
        gcode_path = plate->get_tmp_gcode_path();
    const int                          ticket = m_reading->begin();
    std::weak_ptr<U1Printers::Reading> open   = m_reading;
    update_buttons();
    // Only asked for when it may be used: the picked way is the LAN, whatever the account could do.
    const bool may = (row->ways & U1Printers::WAY_ACCOUNT) && (!lan || use == U1Printers::AccountUse::PersonChose);
    const std::shared_ptr<SnapmakerAccount::Account> account = may ? SnapmakerAccount::current() : nullptr;
    // Detached, so that neither another pick nor Cancel waits for a printer that is switched off.
    std::thread([this, open, ticket, row = *row, use, lan, account, filaments = m_filaments, gcode_path]() {
        auto look = std::make_shared<U1LanSend::Look>();
        bool through_account = false;
        try {
            if (lan) {
                *look = U1LanSend::look_at(row.lan, filaments, gcode_path);
                look->not_by_account = U1AccountSend::plate_refusal(filaments, WorkListPage::read_file_meta(gcode_path));
            }
            through_account = U1Printers::route_for(row, look->there, use).via == U1Printers::Route::Via::Account;
            if (through_account && account)
                *look = U1AccountSend::look_at(*account, row.account_serial, row.name, filaments, gcode_path);
            else if (through_account)
                look->refusal = _u8L("Login information expired. Please log in again.");
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "U1LanSendDialog: reading the printer failed: " << e.what();
            look->refusal = into_u8(format_wxstr(_L("\"%1%\" did not report its toolheads."), from_u8(row.name)));
        }
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, open, ticket, look, through_account]() {
            const std::shared_ptr<U1Printers::Reading> reading = open.lock();
            if (reading && reading->accept(ticket))
                show_look(std::move(*look), through_account);
        });
    }).detach();
}

void U1LanSendDialog::show_way(bool through_account)
{
    const U1Printers::Row* row  = picked();
    const wxString         name = from_u8(row->name);
    if (through_account) {
        SetTitle(format_wxstr(_L("Send to \"%1%\""), name));
        m_way_line->SetLabel(format_wxstr(_L("To %1%, through the Snapmaker account: the file goes to Snapmaker's service, and the printer fetches it "
                                             "there."),
                                          name));
    } else {
        SetTitle(format_wxstr(_L("Send to \"%1%\" (%2%)"), name, from_u8(SnapmakerLan::address_of(row->lan))));
        m_way_line->SetLabel(format_wxstr(_L("To %1%, over your network."), name));
    }
    m_way_line->Wrap(note_wrap_width());
    m_way_line->Show();
}

void U1LanSendDialog::fit_again()
{
    content_sizer->Layout();
    Layout();
    Fit();
}

void U1LanSendDialog::show_look(U1LanSend::Look look, bool through_account)
{
    U1Printers::Row& row         = m_rows[size_t(m_device_sel)];
    m_through_account            = through_account;
    m_answered                   = look.refusal.empty();
    m_filaments                  = std::move(look.filaments);
    m_heads                      = std::move(look.heads);
    m_auto                       = std::move(look.mapping);
    m_device_status.probed       = m_answered; // else the reason stands alone, without "Status: unknown"
    m_device_status.online       = m_answered && look.status.online;
    m_device_status.state        = look.status.state;
    m_device_status.note         = look.refusal;
    for (const SnapmakerLan::Toolhead& h : m_heads) {
        PrintHostDevices::Slot s;
        s.index    = h.index;
        s.type     = h.type;
        s.sub_type = h.sub_type;
        s.vendor   = h.vendor;
        s.color    = h.color;
        s.loaded   = h.loaded;
        s.nozzle   = h.nozzle;
        m_device_status.slots.push_back(std::move(s));
    }
    m_device_status.slots_have_filaments = !m_heads.empty();
    if (m_answered && m_heads.empty())
        m_device_status.note = into_u8(format_wxstr(_L("\"%1%\" did not report its toolheads."), from_u8(row.name)));
    m_ready = m_device_status.online && !m_heads.empty() && !look.status.printing();
    // Silent at its address, and the account has it: a way for a person to choose, not one this dialog takes.
    const std::string misfit   = look.not_by_account;
    const bool        silent   = !through_account && !look.there;
    const bool        instead  = silent && (row.ways & U1Printers::WAY_ACCOUNT);
    m_retry->Show(!m_ready && (!through_account || misfit.empty()));
    m_instead->Show(instead && misfit.empty());
    if (instead && !misfit.empty())
        m_device_status.note += " " + misfit;
    show_way(through_account);
    if (!through_account)
        U1Printers::set_lan_presence(row, look.there);
    else if (misfit.empty())
        row.presence = m_answered ? U1Printers::Presence::Online : U1Printers::Presence::Offline;
    update_labels();
    apply_device_status();
    update_buttons();
    fit_again();
    move_to_one_online();
}

// ---- the Snapmaker account's half of the list ----

void U1LanSendDialog::show_account_line(const wxString& text, bool log_in, bool add, bool again)
{
    m_account_line->SetLabel(text);
    m_account_line->Wrap(note_wrap_width());
    m_account_line->Show(!text.empty());
    m_log_in->Show(log_in);
    m_add_address->Show(add);
    m_ask_account->Show(again);
    fit_again();
}

// Asks Snapmaker's service for the account's printers. The dialog is open for a U1 by now, and nothing was asked before.
void U1LanSendDialog::read_account()
{
    const std::shared_ptr<SnapmakerAccount::Account> account = SnapmakerAccount::current();
    if (!account) {
        show_printers(m_rows, {});
        if (m_rows.empty())
            show_account_line(_L("No Snapmaker U1 to send to yet. Log in to the Snapmaker account it is bound to, or add it by its IP address."), true, true, false);
        else
            show_account_line(wxEmptyString, false, false, false);
        return;
    }
    show_account_line(_L("Reading the printers of the Snapmaker account..."), false, false, false);
    std::weak_ptr<U1Printers::Reading> open = m_reading;
    std::thread([this, open, account]() {
        auto list = std::make_shared<SnapmakerAccount::Account::List>();
        bool over = false;
        try {
            *list = account->refresh();
            over  = account->ended();
        } catch (const std::exception&) {
            BOOST_LOG_TRIVIAL(error) << "U1LanSendDialog: reading the account's printers failed";
            list->trouble.kind = SnapmakerAccount::Trouble::Unreachable;
        }
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, open, list, over]() {
            if (!open.expired())
                show_account(*list, over);
        });
    }).detach();
}

void U1LanSendDialog::show_account(const SnapmakerAccount::Account::List& list, bool over)
{
    show_printers(m_rows, over ? std::vector<SnapmakerAccount::CloudPrinter>() : list.printers);
    if (over)
        show_account_line(_L("Login information expired. Please log in again."), true, m_rows.empty(), false);
    else if (list.trouble)
        show_account_line(_L("The printers of the Snapmaker account could not be read.") + " " + from_u8(SnapmakerAccount::words(list.trouble)), false,
                          m_rows.empty(), true);
    else if (m_rows.empty())
        show_account_line(_L("No Snapmaker U1 is bound to the signed-in Snapmaker account. Add the printer by its IP address."), false, true, true);
    else
        show_account_line(wxEmptyString, false, false, false);
}

// The list with what the account has now. The picked printer stays picked; what was read of it stays too, unless its way
// through the account came or went.
void U1LanSendDialog::show_printers(std::vector<U1Printers::Row> rows, const std::vector<SnapmakerAccount::CloudPrinter>& printers)
{
    const U1Printers::Row* before = picked();
    const std::string      id     = before ? before->id : std::string();
    const unsigned         ways   = before ? before->ways : 0;
    m_rows                       = std::move(rows);
    U1Printers::join_account(m_rows, printers);
    m_devices = devices();
    m_combo_devices->Set(device_labels());

    const U1Printers::Row* now = id.empty() ? nullptr : U1Printers::find(m_rows, id);
    int                    sel = now ? int(now - m_rows.data()) : -1;
    if (!m_touched || sel < 0) {
        // Until the person picks: the printer this was opened for may have come with the account only now.
        bool      by_presence = false;
        const int first       = U1Printers::preselect(m_rows, m_start.pick, m_start.last_sent, &by_presence);
        if (sel < 0 || (!by_presence && first >= 0)) {
            sel           = first;
            m_by_presence = by_presence;
        }
    }
    m_device_sel = std::max(sel, 0);
    m_combo_devices->SetSelection(m_device_sel);
    show_list();
    const U1Printers::Row* after = picked();
    if (!after || after->id != id)
        read_printer(U1Printers::AccountUse::No);
    else if (after->ways != ways && !m_ready && !m_reading->pending())
        read_printer(U1Printers::AccountUse::No); // it may be reached now, or not any more
    else
        fit_again();
    move_to_one_online();
}

void U1LanSendDialog::log_in()
{
    wxGetApp().sm_request_login(true);
    SnapmakerAccount::forget(); // whatever became of the sign-in before
    m_sign_in.Start(500);       // the answer about who signed in may come after the login window has closed
    read_account();
}

void U1LanSendDialog::add_by_address()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return;
    DynamicPrintConfig& config = bundle->printers.get_edited_preset().config;
    const std::string   model  = config.opt_string("printer_model");
    PrintHostDevicesDialog(this, &config, model, from_u8(model)).ShowModal();
    show_printers(U1Printers::rows(), SnapmakerAccount::cached_printers());
    ask_who_is_online();
    read_account();
}

void U1LanSendDialog::update_labels()
{
    const wxArrayString labels = device_labels();
    for (size_t i = 0; i < labels.size() && i < m_combo_devices->GetCount(); ++i)
        if (m_combo_devices->GetString(unsigned(i)) != labels[i])
            m_combo_devices->SetString(unsigned(i), labels[i]);
    m_combo_devices->SetSelection(m_device_sel);
}

void U1LanSendDialog::update_buttons()
{
    const U1Printers::Row* row     = picked();
    const bool             pending = m_reading->pending();
    auto                   enable  = [this](int id, bool on) {
        if (Button* b = get_button(id))
            b->Enable(on);
    };
    enable(wxID_OK, !pending && m_answered);
    enable(wxID_YES, !pending && !print_blocked());
    // The Work List sends to a printer by its address only.
    enable(ID_ADD_TO_WORK_LIST, !pending && row != nullptr && (row->ways & U1Printers::WAY_LAN));
}

// The list's "Offline", and the printer to start on when nobody has picked one.
void U1LanSendDialog::ask_who_is_online()
{
    std::vector<SnapmakerLan::Device> printers;
    for (const U1Printers::Row& r : m_rows)
        if (r.ways & U1Printers::WAY_LAN)
            printers.push_back(r.lan);
    if (printers.size() < 2)
        return;
    std::weak_ptr<U1Printers::Reading> open = m_reading;
    std::thread([this, open, printers]() {
        auto online = std::make_shared<std::map<std::string, bool>>();
        try {
            const std::vector<SnapmakerLan::Status> states = SnapmakerLan::status_all(printers, 6000);
            for (size_t i = 0; i < states.size() && i < printers.size(); ++i)
                (*online)["sm:" + printers[i].id] = states[i].online;
        } catch (...) {
            return;
        }
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, open, online]() {
            if (!open.expired())
                show_who_is_online(*online);
        });
    }).detach();
}

void U1LanSendDialog::show_who_is_online(const std::map<std::string, bool>& online)
{
    for (size_t i = 0; i < m_rows.size(); ++i) {
        const auto it = online.find(m_rows[i].id);
        if (it != online.end() && (m_rows[i].ways & U1Printers::WAY_LAN) && ((int) i != m_device_sel || m_reading->pending()))
            U1Printers::set_lan_presence(m_rows[i], it->second); // the picked one has answered for itself
    }
    update_labels();
    move_to_one_online();
}

void U1LanSendDialog::move_to_one_online()
{
    if (!m_by_presence)
        return;
    const int better = U1Printers::preselect(m_rows, "", "");
    if (better >= 0 && better != m_device_sel && m_rows[size_t(better)].presence == U1Printers::Presence::Online &&
        picked() != nullptr && picked()->presence == U1Printers::Presence::Offline) {
        m_by_presence = false;
        m_device_sel  = better;
        m_combo_devices->SetSelection(better);
        read_printer(U1Printers::AccountUse::No);
    }
}

int U1LanSendDialog::preselect_slot(const SendPlateFilament& f) const
{
    const int head = f.index >= 0 && f.index < (int) m_auto.size() ? m_auto[size_t(f.index)] : -1;
    return head < (int) m_heads.size() ? head : -1;
}

wxString U1LanSendDialog::mapping_warning() const
{
    wxString text;
    for (const SnapmakerLan::MapFault& fault : SnapmakerLan::mapping_faults(m_filaments, toolheads(), m_heads))
        text += (text.empty() ? "" : "\n") + U1LanSend::fault_text(fault, m_filaments, m_heads);
    return text;
}

// The nozzle of each toolhead: what the warnings above are about, and nothing the swatches show.
void U1LanSendDialog::rebuild_vendor_options()
{
    if (!m_vendor_panel || !m_vendor_sizer)
        return;
    m_vendor_sizer->Clear(true);
    wxString text;
    for (const SnapmakerLan::Toolhead& h : m_heads) {
        if (h.nozzle <= 0)
            continue;
        text += text.empty() ? _L("Nozzles") + ": " : wxString(", ");
        text += wxString::Format("T%d ", h.index + 1) + from_u8(format_diameter_to_str(h.nozzle)) + " mm";
        if (h.flow == "high_flow")
            text += " " + _L("High Flow");
    }
    if (!text.empty()) {
        auto* line = new wxStaticText(m_vendor_panel, wxID_ANY, text);
        line->Wrap(note_wrap_width());
        m_vendor_sizer->Add(line, 0);
    }
    m_vendor_panel->Show(!text.empty());
    m_vendor_panel->Layout();
}

bool U1LanSendDialog::print_blocked() const { return !m_ready; }

bool U1LanSendDialog::confirm_qidi_start()
{
    if (m_snapmakers_dialog)
        return true; // it maps and asks itself
    // A start that cannot go right is not asked about: pick another toolhead, or upload only.
    const wxString faults = mapping_warning();
    if (!faults.empty()) {
        MessageDialog(this, faults + "\n\n" + _L("Pick another toolhead, or press Upload to send the file without starting it."),
                      _L("The print was not started"), wxOK | wxICON_WARNING)
            .ShowModal();
        return false;
    }
    return PrintHostSendDialog::confirm_qidi_start(); // asks about a toolhead that holds another material
}

} // namespace GUI
} // namespace Slic3r
