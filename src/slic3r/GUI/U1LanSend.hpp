#ifndef slic3r_GUI_U1LanSend_hpp_
#define slic3r_GUI_U1LanSend_hpp_

#include "PrintHostDialogs.hpp"
#include "RemoteSend.hpp"
#include "SnapmakerAccount.hpp"
#include "SnapmakerLan.hpp"
#include "U1Printers.hpp"
#include "../Utils/PrintHost.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <wx/timer.h>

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
// `there`: the printer with that serial number did answer, whatever it said.
std::string refusal_now(const SnapmakerLan::Device& printer, bool print, bool* there = nullptr);

// What the send dialog shows of a printer, all from one look at it. Worker thread (several seconds without an answer).
struct Look
{
    std::string                             refusal; // why nothing can be sent to it now, "" = it answers
    bool                                    there { false }; // this very printer answered at its address, even if with a refusal
    SnapmakerLan::Status                    status;
    std::vector<SnapmakerLan::Toolhead>     heads;
    std::vector<SnapmakerLan::FileFilament> filaments; // the plate's, with the nozzles the file was sliced for
    std::vector<int>                        mapping;   // SnapmakerLan::auto_match of the two
    std::string                             not_by_account; // why this plate cannot go through the account, "" = it can
};
Look look_at(const SnapmakerLan::Device& printer, std::vector<SnapmakerLan::FileFilament> filaments, const std::string& gcode_path);

// "A print is already being sent to ..."
std::string gate_text(const std::string& name);
// What `p` needs to be right before anything goes to its printer over the LAN, "" = it is: who answers, what it is doing,
// what its toolheads hold now. Leaves the questions to ask again before the start in p->before_start. Worker thread.
std::string check(RemoteSend::Prepared& p);
// `sink` with the texts a person reads for a closed gate and a start in doubt, and the archive's record put right.
RemoteSend::Sink for_person(RemoteSend::Sink sink, const std::string& name);

// The whole send. Worker thread; ends with sink.done. `cancelled` is asked between the steps and during the upload;
// a cancelled send ends with an empty error text.
// `accepted` is called once the printer can take the file, before any of it leaves.
void run(std::shared_ptr<RemoteSend::Prepared> p, std::function<bool()> cancelled, RemoteSend::Sink sink, const std::function<void()>& accepted = {});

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

protected:
    virtual void transfer(std::function<bool()> cancelled, RemoteSend::Sink sink) const { run(m_job, std::move(cancelled), std::move(sink)); }
    std::shared_ptr<RemoteSend::Prepared> m_job;

private:
    mutable bool                          m_on_printer { false };
};

} // namespace U1LanSend

// The send dialog for a Snapmaker U1: the print-host one, with a list of the printers this PC and the signed-in Snapmaker
// account know (hidden while there is one) and a toolhead of the picked one for every filament. Each printer is asked on a
// worker, and the buttons are off until it has answered. One with an address is asked there; when it is silent and the
// account has it, a button offers the account for this one send (U1Printers::route_for).
class U1LanSendDialog : public PrintHostSendDialog
{
public:
    struct Start
    {
        std::string pick;      // the printer the Device tab shows, as a row's id; "" = none
        std::string last_sent; // the one sent to before
        bool        snapmakers_dialog { false }; // the Device tab shows Snapmaker's page: its own print dialog is offered too
        std::string page_printer;                // the printer that page is connected to, "" = none
    };
    // `plate`: 0-based. `all_plates`: "Print all" was asked for, and the dialog says that one plate goes out.
    U1LanSendDialog(const boost::filesystem::path& file_name, std::vector<U1Printers::Row> rows, Start start, int plate, bool all_plates);
    ~U1LanSendDialog() override;

    void init() override;
    void EndModal(int ret) override;
    // The toolhead of each project filament, -1 = none picked (or not used).
    std::vector<int> toolheads() const;
    // The picked printer, null = there is none.
    const U1Printers::Row*         picked() const;
    // It is reached through the Snapmaker account: it has no address, or the person chose that because it was silent there.
    bool                           through_account() const { return m_through_account; }
    // The person wants Snapmaker's own print dialog instead.
    bool                           snapmakers_dialog() const { return m_snapmakers_dialog; }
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
    std::vector<PrintHostDevices::Device> devices() const;
    void show_list();
    void fit_again();
    void read_printer(U1Printers::AccountUse use);
    void show_way(bool through_account);
    void ask_who_is_online();
    void show_who_is_online(const std::map<std::string, bool>& online);
    void move_to_one_online();
    void show_look(U1LanSend::Look look, bool through_account);
    void read_account();
    void show_account(const SnapmakerAccount::Account::List& list, bool over);
    void show_account_line(const wxString& text, bool log_in, bool add, bool again);
    void show_printers(std::vector<U1Printers::Row> rows, const std::vector<SnapmakerAccount::CloudPrinter>& printers);
    void log_in();
    void add_by_address();
    void update_labels();
    void update_buttons();

    std::vector<U1Printers::Row>            m_rows;
    Start                                   m_start;
    bool                                    m_by_presence { false }; // nobody chose the picked one: one that is online may take its place
    bool                                    m_touched { false };     // the person has picked, or asked again
    bool                                    m_started { false };
    int                                     m_plate { 0 };
    bool                                    m_all_plates { false };
    bool                                    m_answered { false }; // the printer answered: a file can go there
    bool                                    m_ready { false };    // and it can be told to print
    bool                                    m_through_account { false };
    bool                                    m_snapmakers_dialog { false };
    std::shared_ptr<U1Printers::Reading>    m_reading { std::make_shared<U1Printers::Reading>() }; // GUI thread only; gone = closed
    wxStaticText*                           m_way_line { nullptr };
    Button*                                 m_retry { nullptr };
    Button*                                 m_instead { nullptr };
    wxStaticText*                           m_account_line { nullptr };
    Button*                                 m_log_in { nullptr };
    Button*                                 m_add_address { nullptr };
    Button*                                 m_ask_account { nullptr };
    wxTimer                                 m_sign_in; // after "Log in", until somebody is signed in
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
