#ifndef slic3r_GUI_U1LanSend_hpp_
#define slic3r_GUI_U1LanSend_hpp_

#include "PrintHostDialogs.hpp"
#include "RemoteSend.hpp"
#include "SnapmakerLan.hpp"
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

// The send dialog of such a printer: the print-host one, for this printer only, with a toolhead for every filament.
class U1LanSendDialog : public PrintHostSendDialog
{
public:
    // `plate`: 0-based. `all_plates`: "Print all" was asked for, and the dialog says that one plate goes out.
    U1LanSendDialog(const boost::filesystem::path& file_name, const SnapmakerLan::Device& printer, int plate, bool all_plates);

    void init() override;
    void EndModal(int ret) override;
    // The toolhead of each project filament, -1 = none picked (or not used).
    std::vector<int> toolheads() const;

protected:
    void     refresh_device_status() override;
    int      preselect_slot(const SendPlateFilament& f) const override;
    wxString mapping_warning() const override;
    void     rebuild_vendor_options() override;
    bool     print_blocked() const override;
    bool     confirm_qidi_start() override;

private:
    SnapmakerLan::Device                    m_printer;
    int                                     m_plate { 0 };
    bool                                    m_all_plates { false };
    bool                                    m_ready { false }; // the printer answered, and can be told to print
    std::vector<SnapmakerLan::FileFilament> m_filaments;
    std::vector<SnapmakerLan::Toolhead>     m_heads;
    std::vector<int>                        m_auto;
};

} // namespace GUI
} // namespace Slic3r

#endif
