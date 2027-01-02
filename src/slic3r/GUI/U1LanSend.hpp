#ifndef slic3r_GUI_U1LanSend_hpp_
#define slic3r_GUI_U1LanSend_hpp_

#include "PrintHostDialogs.hpp"
#include "RemoteSend.hpp"
#include "SnapmakerLan.hpp"
#include "U1Printers.hpp"
#include "../Utils/PrintHost.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

// The desktop's send to a Snapmaker U1 added by IP address and picked on the Device tab: over the LAN, to that
// printer and no other. The transfer, the toolhead mapping and the start are the phone hub's and the Work List's
// (RemoteSend::run_on_lan); what is added here is that the printer is asked who it is, what it is doing and what its
// toolheads hold before anything is sent, and once more before the start.

namespace Slic3r {
namespace GUI {
namespace U1LanSend {

// A finding of SnapmakerLan::mapping_faults as the person reads it.
wxString fault_text(const SnapmakerLan::MapFault& fault, const std::vector<SnapmakerLan::FileFilament>& filaments,
                    const std::vector<SnapmakerLan::Toolhead>& heads);

// Why nothing may be sent to `printer` now, "" when it may: the printer with that serial number has to answer at the
// address, without a login, and for a print it must not be busy. Asks the printer (blocking, a few seconds).
std::string refusal_now(const SnapmakerLan::Device& printer, bool print);

// What the send dialog shows of a printer, all from one look at it. Worker thread (several seconds without an answer).
struct Look
{
    std::string                             refusal; // why nothing can be sent to it now, "" = it answers
    SnapmakerLan::Status                    status;
    std::vector<SnapmakerLan::Toolhead>     heads;
    std::vector<SnapmakerLan::FileFilament> filaments; // the plate's, with the nozzles the file was sliced for
    std::vector<int>                        mapping;   // SnapmakerLan::auto_match of the two
};
Look look_at(const SnapmakerLan::Device& printer, std::vector<SnapmakerLan::FileFilament> filaments, const std::string& gcode_path);

// The whole send. Worker thread; ends with sink.done. `cancelled` is asked between the steps and during the upload;
// a cancelled send ends with an empty error text.
void run(std::shared_ptr<RemoteSend::Prepared> p, std::function<bool()> cancelled, RemoteSend::Sink sink);

// The same as a job of the print-host queue, which gives it progress, cancel and the error window. Made for one send.
class Host : public PrintHost
{
public:
    explicit Host(std::shared_ptr<RemoteSend::Prepared> job) : m_job(std::move(job)) {}

    const char* get_name() const override { return "Snapmaker U1"; }
    bool        test(wxString& curl_msg) const override;
    wxString    get_test_ok_msg() const override;
    wxString    get_test_failed_msg(wxString& msg) const override;
    bool        upload(PrintHostUpload upload_data, ProgressFn progress_fn, ErrorFn error_fn, InfoFn info_fn) const override;
    bool        uploaded_but_not_started() const override { return m_on_printer; }
    bool        records_itself() const override { return true; }
    bool        has_auto_discovery() const override { return false; }
    bool        can_test() const override { return true; }
    PrintHostPostUploadActions get_post_upload_actions() const override { return PrintHostPostUploadAction::StartPrint; }
    std::string get_host() const override;

private:
    std::shared_ptr<RemoteSend::Prepared> m_job;
    mutable bool                          m_on_printer { false };
};

} // namespace U1LanSend

// The send dialog for the U1 printers of this PC: the print-host one, with a list of those printers (hidden while there is
// one thing to pick) and a toolhead of the picked one for every filament. Each printer is asked on a worker, and the
// buttons are off until it has answered. While the Device tab is on the Snapmaker account, the list ends with that
// account: nothing is mapped here then, and the caller goes on with Snapmaker's own print dialog.
class U1LanSendDialog : public PrintHostSendDialog
{
public:
    // `select`: a row's id, or SnapmakerLan::ACCOUNT_ROW. `by_presence`: nobody chose it (U1Printers::preselect), so the
    // first printer that turns out to be online takes its place. `plate`: 0-based. `all_plates`: "Print all" was asked
    // for, and the dialog says that one plate goes out.
    U1LanSendDialog(const boost::filesystem::path& file_name, std::vector<U1Printers::Row> rows, bool account_row, const std::string& select,
                    bool by_presence, int plate, bool all_plates);
    ~U1LanSendDialog() override;

    void init() override;
    void EndModal(int ret) override;
    // The toolhead of each project filament, -1 = none picked (or not used).
    std::vector<int> toolheads() const;
    // The picked printer, null = the Snapmaker account.
    const U1Printers::Row*         picked() const;
    // Leveling, flow calibration, time-lapse. Nothing for a plain Upload.
    SnapmakerLan::PrintPreferences preferences() const;

protected:
    wxArrayString device_labels() const override;
    void     add_below_devices() override;
    void     add_below_device_note() override;
    void     add_print_options() override;
    void     refresh_device_status() override;
    int      preselect_slot(const SendPlateFilament& f) const override;
    wxString mapping_warning() const override;
    void     rebuild_vendor_options() override;
    bool     print_blocked() const override;
    bool     confirm_qidi_start() override;

private:
    void ask_who_is_online();
    void show_who_is_online(const std::vector<SnapmakerLan::Status>& states);
    void show_look(U1LanSend::Look look);
    void update_labels();
    void update_buttons();

    std::vector<U1Printers::Row>            m_rows;
    bool                                    m_account_row { false };
    bool                                    m_by_presence { false };
    bool                                    m_started { false };
    int                                     m_plate { 0 };
    bool                                    m_all_plates { false };
    bool                                    m_answered { false }; // the printer answered: a file can go there
    bool                                    m_ready { false };    // and it can be told to print
    std::shared_ptr<U1Printers::Reading>    m_reading { std::make_shared<U1Printers::Reading>() }; // GUI thread only; gone = closed
    wxStaticText*                           m_way_line { nullptr };
    Button*                                 m_retry { nullptr };
    wxPanel*                                m_options_panel { nullptr };
    wxCheckBox*                             m_check_level { nullptr };
    wxCheckBox*                             m_check_flow { nullptr };
    wxCheckBox*                             m_check_time_lapse { nullptr };
    std::vector<SnapmakerLan::FileFilament> m_plate_filaments_u1; // as the plate has them, before any printer was asked
    std::vector<SnapmakerLan::FileFilament> m_filaments;
    std::vector<SnapmakerLan::Toolhead>     m_heads;
    std::vector<int>                        m_auto;
};

} // namespace GUI
} // namespace Slic3r

#endif
