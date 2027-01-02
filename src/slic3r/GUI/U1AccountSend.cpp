#include "U1AccountSend.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "NotificationManager.hpp"
#include "Plater.hpp"
#include "../Utils/WorkListPage.hpp"
#include "format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>

using nlohmann::json;

namespace Slic3r {
namespace GUI {
namespace U1AccountSend {

namespace Route = SnapmakerCloudRoute;

static std::string named(const wxString& text, const std::string& name) { return into_u8(format_wxstr(text, from_u8(name))); }

static std::string silence(Route::Session& session, const std::string& name)
{
    const std::string why = session.why();
    return named(_L("\"%1%\" did not answer through the Snapmaker account."), name) + (why.empty() ? std::string() : " " + why);
}

static std::string not_listed(const std::string& name) { return named(_L("The signed-in Snapmaker account does not list \"%1%\"."), name); }

std::string plate_refusal(const std::vector<SnapmakerLan::FileFilament>& filaments, const WorkListPage::FileMeta& meta)
{
    const bool beyond = std::any_of(filaments.begin(), filaments.end(), [&meta](const SnapmakerLan::FileFilament& f) {
        return f.used && !WorkListPage::tool_can_be_mapped(meta, f.gcode_tool(), SnapmakerLan::TOOLHEAD_COUNT);
    });
    return beyond ? into_u8(_L("This plate prints with multiACE's filament changers, which cannot be used through the Snapmaker account. It needs the printer on your network.")) :
                    std::string();
}

U1LanSend::Look look_at(SnapmakerAccount::Account& account, const std::string& serial, const std::string& name,
                        std::vector<SnapmakerLan::FileFilament> filaments, const std::string& gcode_path)
{
    U1LanSend::Look look;
    look.filaments = std::move(filaments);
    const WorkListPage::FileMeta meta = WorkListPage::read_file_meta(gcode_path);
    look.refusal = look.not_by_account = plate_refusal(look.filaments, meta);
    if (!look.refusal.empty())
        return look;
    const std::shared_ptr<Route::Session> session = account.session_for(serial);
    if (!session) {
        look.refusal = not_listed(name);
        return look;
    }
    const Route::State state = Route::read_state(*session, session->serial(), Route::Limits().state_ms);
    if (!state.answered) {
        look.refusal = silence(*session, name);
        return look;
    }
    look.status = state.st;
    look.heads  = state.heads;
    SnapmakerLan::apply_sliced_nozzles(look.filaments, look.heads, meta);
    look.mapping = SnapmakerLan::auto_match(look.filaments, look.heads);
    return look;
}

void run(std::shared_ptr<RemoteSend::Prepared> p, std::shared_ptr<SnapmakerAccount::Account> account, std::function<bool()> cancelled,
         RemoteSend::Sink sink, std::function<void()> went_lan)
{
    const bool        print        = p->mode == "print";
    const std::string nothing_sent = " " + into_u8(_L("Nothing was sent."));
    auto              stopped      = [cancelled]() { return cancelled && cancelled(); };
    auto              refuse       = [&sink, &nothing_sent](const std::string& why) { sink.done(false, why + nothing_sent, json::object()); };

    // Whether the printer itself answers at the address it was added by, if it has one. Not whether a print can go there:
    // that is the LAN send's to say, and its answer stands.
    const SnapmakerLan::Device lan    = p->lan;
    const auto                 on_lan = [lan]() {
        SnapmakerLan::Device found;
        std::string          detail;
        return !lan.ip.empty() && SnapmakerLan::identify_u1(SnapmakerLan::address_of(lan), lan.id, found, detail) == SnapmakerLan::U1Check::Ok;
    };

    if (U1SendGate::held(lan.id))
        return refuse(U1LanSend::gate_text(p->printer_name));
    if (on_lan()) {
        p->history_connection = "snapmaker_lan";
        return U1LanSend::run(p, std::move(cancelled), std::move(sink), went_lan);
    }
    const WorkListPage::FileMeta meta = WorkListPage::read_file_meta(p->upload.source_path.string());
    if (const std::string why = plate_refusal(p->file_filaments, meta); !why.empty())
        return refuse(why);
    const std::shared_ptr<Route::Session> session = account ? account->session_for(lan.id) : nullptr;
    if (!session)
        return refuse(account && !account->ended() ? not_listed(p->printer_name) : into_u8(_L("Login information expired. Please log in again.")));
    const Route::State state = Route::read_state(*session, session->serial(), Route::Limits().state_ms);
    if (!state.answered)
        return refuse(silence(*session, p->printer_name));
    if (print) {
        p->toolheads = state.heads;
        if (p->toolheads.empty())
            return refuse(named(_L("\"%1%\" did not report its toolheads."), p->printer_name));
        SnapmakerLan::apply_sliced_nozzles(p->file_filaments, p->toolheads, meta);
        const std::vector<SnapmakerLan::MapFault> faults = SnapmakerLan::mapping_faults(p->file_filaments, p->mapping, p->toolheads);
        if (!faults.empty())
            return refuse(into_u8(U1LanSend::fault_text(faults.front(), p->file_filaments, p->toolheads)));
    }
    if (stopped()) {
        sink.done(false, "", json::object());
        return;
    }
    p->cancelled          = stopped;
    p->cloud              = true;
    p->cloud_session      = session;
    p->cloud_serial       = session->serial();
    p->cloud_storage      = account->storage(stopped);
    p->history_connection = "snapmaker_cloud";
    if (p->cloud_serial.empty() || !p->cloud_storage)
        return refuse(into_u8(_L("Login information expired. Please log in again.")));
    p->lan_is_back = [on_lan, went_lan, nothing_sent, job = std::weak_ptr<RemoteSend::Prepared>(p)](std::string& refusal) {
        const auto p = job.lock();
        if (!p || !on_lan())
            return false;
        refusal = U1LanSend::check(*p);
        if (!refusal.empty())
            refusal += nothing_sent;
        else if (went_lan)
            went_lan();
        return true;
    };

    sink           = U1LanSend::for_person(std::move(sink), p->printer_name);
    const auto done = sink.done;
    sink.done       = [done](bool ok, const std::string& error, const json& result) {
        // Nothing was started, and the reason is the account's: what became of the file is added here.
        if (!ok && result.value("returned", false) && !result.value("gate", false) && !error.empty())
            done(ok, error + " " + into_u8(result.value("left", false) ? _L("The print was not started.") : _L("Nothing was sent.")), result);
        else
            done(ok, error, result);
    };
    RemoteSend::run_on_lan(p, sink);
}

bool Host::test(wxString& msg) const
{
    const std::shared_ptr<Route::Session> session = m_account->session_for(m_job->lan.id);
    if (session && Route::read_state(*session, session->serial(), Route::Limits().state_ms).answered)
        return true;
    msg = from_u8(session ? silence(*session, m_job->printer_name) : not_listed(m_job->printer_name));
    return false;
}

void Host::transfer(std::function<bool()> cancelled, RemoteSend::Sink sink) const
{
    run(m_job, m_account, std::move(cancelled), std::move(sink), [name = m_job->printer_name]() {
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([name]() {
            if (Plater* plater = wxGetApp().plater())
                plater->get_notification_manager()->push_notification(
                    NotificationType::CustomNotification, NotificationManager::NotificationLevel::RegularNotificationLevel,
                    named(_L("\"%1%\" answers on your network, so the file goes there directly and not through the Snapmaker account."), name));
        });
    });
}

} // namespace U1AccountSend
} // namespace GUI
} // namespace Slic3r
