#include "U1PageBridge.hpp"

#include "I18N.hpp"
#include "RemoteAccess.hpp"
#include "SnapmakerAccount.hpp"
#include "U1DeviceTab.hpp"
#include "U1Page.hpp"
#include "libslic3r/AgentTestMode.hpp"

#include <boost/log/trivial.hpp>

#include <thread>

namespace Slic3r {
namespace GUI {
namespace U1PageBridge {

using json = nlohmann::json;

namespace {

U1Page::Session& session()
{
    static U1Page::Session one;
    return one;
}

U1DeviceTab::Ways& ways()
{
    static U1DeviceTab::Ways all;
    return all;
}

} // namespace

bool handle(const std::string& message, const std::string& id, std::weak_ptr<bool> alive, View view)
{
    U1Page::Ask ask;
    if (!U1Page::parse_message(message, ask) || ask.id != id)
        return false;
    if (ask.call == "shown") {
        // Asked by a page that has just loaded: behind another tab it waits until it is looked at.
        view.reply({ { "n", ask.n }, { "ok", true }, { "result", { { "shown", view.is_shown() } } } });
        return true;
    }
    if (ask.call == "storage") {
        view.show_storage();
        view.reply({ { "n", ask.n }, { "ok", true }, { "result", json::object() } });
        return true;
    }
    if (ask.call == "instead" || ask.call == "account") {
        if (ask.call == "instead")
            ways().choose_account(ask.id);
        view.reply({ { "n", ask.n }, { "ok", true }, { "result", json::object() } });
        if (ask.call == "account")
            view.account(ask.args.value("what", json("")).is_string() ? ask.args["what"].get<std::string>() : std::string());
        return true;
    }
    const std::shared_ptr<SnapmakerAccount::Account> account = SnapmakerAccount::current();
    const json                                       start   = ask.call == "read" ? view.start() : json();
    std::thread([ask, alive, view, account, start]() {
        auto answer = std::make_shared<json>(json { { "n", ask.n }, { "ok", false } });
        try {
            // Agent test mode: no command reaches a printer (the question before it is only a reading).
            if (ask.call == "command" && ask.args.value("confirmed", json()) == true && AgentTestMode::refuse("printer control"))
                throw U1Page::Refusal(AgentTestMode::refusal("printer control"));
            (*answer)["result"] = U1DeviceTab::serve(session(), ways(), account, ask, start);
            (*answer)["ok"]     = true;
        } catch (const U1Page::Refusal& e) {
            (*answer)["error"] = e.what();
        } catch (const std::exception& e) {
            BOOST_LOG_TRIVIAL(error) << "U1Page: " << ask.call << " failed: " << e.what();
            (*answer)["error"] = _u8L("The printer's answer could not be read.");
        }
        RemoteAccess::post_to_app([answer, alive, view]() {
            const auto a = alive.lock();
            if (!a || !*a)
                return;
            json& result = (*answer)["result"];
            if (result.is_object() && result.contains("caps") && result["caps"].is_object())
                result["caps"]["storage"] = view.has_storage();
            view.reply(*answer);
            view.answered();
        });
    }).detach();
    return true;
}

void picked(const std::string& id) { ways().picked(id); }

void stop() { session().stop_all(); }

} // namespace U1PageBridge
} // namespace GUI
} // namespace Slic3r
