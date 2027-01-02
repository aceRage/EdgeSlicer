#ifndef slic3r_GUI_U1AccountSend_hpp_
#define slic3r_GUI_U1AccountSend_hpp_

#include "SnapmakerAccount.hpp"
#include "U1LanSend.hpp"

// The desktop's send to a Snapmaker U1 through the signed-in Snapmaker account, to the printer picked in the dialog and not
// to the one the Device tab shows. The file goes to Snapmaker's service, the printer fetches it and is then told to start
// (SnapmakerCloudRoute::run_print, over the account's own session: SnapmakerAccount).
//
// The LAN comes first: a printer with an address is asked there before anything else and once more right before the file
// leaves this PC. When it answers, the file goes over the LAN, and the person is told.

namespace Slic3r {
namespace GUI {
namespace U1AccountSend {

// What the send dialog shows of an account's printer, as U1LanSend::look_at. Worker thread.
U1LanSend::Look look_at(SnapmakerAccount::Account& account, const std::string& serial, const std::string& name,
                        std::vector<SnapmakerLan::FileFilament> filaments, const std::string& gcode_path);

// Why this plate cannot go through the account at all, "" = it can: a multiACE plate that prints with the changers' tools
// (WorkListPage::tool_can_be_mapped). Any other plate's filaments are put on the four toolheads, however they are numbered.
std::string plate_refusal(const std::vector<SnapmakerLan::FileFilament>& filaments, const WorkListPage::FileMeta& meta);

// The whole send. `p` as prepare_by_ip() makes it, with the address the printer was added by (p->lan.ip "" = none).
// `went_lan` is called when the LAN takes it over, not when the printer answers there but cannot take it. Worker thread; ends with sink.done, as U1LanSend::run.
void run(std::shared_ptr<RemoteSend::Prepared> p, std::shared_ptr<SnapmakerAccount::Account> account, std::function<bool()> cancelled,
         RemoteSend::Sink sink, std::function<void()> went_lan = {});

// As a job of the print-host queue. Made for one send.
class Host : public U1LanSend::Host
{
public:
    Host(std::shared_ptr<RemoteSend::Prepared> job, std::shared_ptr<SnapmakerAccount::Account> account)
        : U1LanSend::Host(std::move(job)), m_account(std::move(account))
    {}
    bool        test(wxString& curl_msg) const override;
    std::string get_host() const override { return "Snapmaker"; }

protected:
    void transfer(std::function<bool()> cancelled, RemoteSend::Sink sink) const override;

private:
    std::shared_ptr<SnapmakerAccount::Account> m_account;
};

} // namespace U1AccountSend
} // namespace GUI
} // namespace Slic3r

#endif
