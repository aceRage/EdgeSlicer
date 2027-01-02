#include "U1LanSend.hpp"

#include "GcodeArchive.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "../Utils/WorkListPage.hpp"
#include "format.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ToolSlots.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/log/trivial.hpp>

#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/utils.h>

#include <algorithm>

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

std::string refusal_now(const SnapmakerLan::Device& printer, bool print)
{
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

void run(std::shared_ptr<RemoteSend::Prepared> p, std::function<bool()> cancelled, RemoteSend::Sink sink)
{
    const bool        print        = p->mode == "print";
    const std::string nothing_sent = " " + into_u8(_L("Nothing was sent."));
    auto              stopped      = [cancelled]() { return cancelled && cancelled(); };
    auto              refuse       = [&sink, &nothing_sent](const std::string& why) { sink.done(false, why + nothing_sent, json::object()); };

    if (const std::string why = refusal_now(p->lan, print); !why.empty())
        return refuse(why);
    if (print) {
        // What the toolheads hold now, not what the dialog read.
        p->toolheads = SnapmakerLan::toolheads(p->lan);
        if (p->toolheads.empty())
            return refuse(into_u8(format_wxstr(_L("\"%1%\" did not report its toolheads."), from_u8(p->printer_name))));
        SnapmakerLan::apply_sliced_nozzles(p->file_filaments, p->toolheads, WorkListPage::read_file_meta(p->upload.source_path.string()));
        const std::vector<SnapmakerLan::MapFault> faults = SnapmakerLan::mapping_faults(p->file_filaments, p->mapping, p->toolheads);
        if (!faults.empty())
            return refuse(into_u8(fault_text(faults.front(), p->file_filaments, p->toolheads)));
        // The upload takes its time: the same questions once more, with the start the next thing the printer hears.
        const SnapmakerLan::Device printer = p->lan;
        p->before_start = [printer]() {
            const std::string why = refusal_now(printer, true);
            return why.empty() ? why : why + " " + into_u8(_L("The file was uploaded, but the print was not started."));
        };
    }
    if (stopped()) {
        sink.done(false, "", json::object());
        return;
    }
    p->cancelled = stopped;

    auto done = sink.done;
    sink.done = [done](bool ok, const std::string& error, const json& result) {
        // The archive's record was made when the file had arrived: a print that did not start is an upload.
        if (!ok && result.contains("archived") && result["archived"].is_string())
            GcodeArchive::set_mode(result["archived"].get<std::string>(), "upload");
        done(ok, error, result);
    };
    RemoteSend::run_on_lan(p, sink);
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
    run(m_job, [&]() { return report(percent); }, sink);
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

U1LanSendDialog::U1LanSendDialog(const fs::path& file_name, const SnapmakerLan::Device& printer, int plate, bool all_plates)
    : PrintHostSendDialog(file_name, PrintHostPostUploadAction::StartPrint, {}, {}, {}, true)
    , m_printer(printer)
    , m_plate(plate)
    , m_all_plates(all_plates)
    , m_filaments(RemoteSend::plate_filaments(plate))
{
    SetTitle(format_wxstr(_L("Send to \"%1%\" (%2%)"), from_u8(printer.name), from_u8(SnapmakerLan::address_of(printer))));
    PrintHostDevices::Device row;
    row.id        = "sm:" + printer.id;
    row.alias     = printer.name;
    row.address   = SnapmakerLan::address_of(printer);
    row.host_type = "moonraker";
    set_devices("", { row }, row.id);
    std::vector<SendPlateFilament> rows;
    for (const SnapmakerLan::FileFilament& f : m_filaments) {
        SendPlateFilament r;
        r.index  = f.index;
        r.type   = f.type;
        r.colour = f.color;
        r.used   = f.used;
        rows.push_back(std::move(r));
    }
    set_plate_filaments(std::move(rows));
}

void U1LanSendDialog::init()
{
    if (m_all_plates)
        content_sizer->Add(new wxStaticText(this, wxID_ANY, _L("Only the current plate is sent.")), 0, wxBOTTOM, VERT_SPACING);
    PrintHostSendDialog::init();
    const wxString name = txt_filename->GetValue();
    if (name.Find('/', true) != wxNOT_FOUND)
        txt_filename->SetValue(name.AfterLast('/'));
}

void U1LanSendDialog::EndModal(int ret)
{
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

void U1LanSendDialog::refresh_device_status()
{
    wxBusyCursor wait;
    m_device_status        = PrintHostDevices::Status();
    m_device_status.probed = true;
    m_heads.clear();
    m_auto.clear();
    m_ready = false;
    const std::string why = U1LanSend::refusal_now(m_printer, false);
    if (!why.empty()) {
        m_device_status.note = why;
        apply_device_status();
        return;
    }
    const SnapmakerLan::Status st = SnapmakerLan::status(m_printer); // refusal_now() has just asked
    m_heads                       = SnapmakerLan::toolheads(m_printer);
    PartPlateList& plates         = wxGetApp().plater()->get_partplate_list();
    if (PartPlate* plate = plates.get_plate(m_plate))
        SnapmakerLan::apply_sliced_nozzles(m_filaments, m_heads, WorkListPage::read_file_meta(plate->get_tmp_gcode_path()));
    m_auto                 = SnapmakerLan::auto_match(m_filaments, m_heads);
    m_device_status.online = st.online;
    m_device_status.state  = st.state;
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
    if (m_heads.empty())
        m_device_status.note = into_u8(format_wxstr(_L("\"%1%\" did not report its toolheads."), from_u8(m_printer.name)));
    m_ready = st.online && !m_heads.empty() && !st.printing();
    apply_device_status();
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
