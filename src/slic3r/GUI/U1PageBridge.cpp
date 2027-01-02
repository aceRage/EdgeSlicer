#include "U1PageBridge.hpp"

#include "I18N.hpp"
#include "RemoteAccess.hpp"
#include "U1LanLink.hpp"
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

// The way to the printer `id` names; null when there is none (any more). A printer reached another way than by its
// address gets its own U1Page::Link here.
std::shared_ptr<U1Page::Link> link_of(const std::string& id)
{
    SnapmakerLan::Device device;
    if (id.compare(0, 3, "sm:") != 0 || !SnapmakerLan::find(id.substr(3), device))
        return nullptr;
    return std::make_shared<U1LanLink>(device);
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
    std::thread([ask, alive, view]() {
        auto answer = std::make_shared<json>(json { { "n", ask.n }, { "ok", false } });
        try {
            // Agent test mode: no command reaches a printer (the question before it is only a reading).
            if (ask.call == "command" && ask.args.value("confirmed", json()) == true && AgentTestMode::refuse("printer control"))
                throw U1Page::Refusal(AgentTestMode::refusal("printer control"));
            (*answer)["result"] = session().call(link_of(ask.id), ask.call, ask.args);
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
        });
    }).detach();
    return true;
}

void stop() { session().stop_all(); }

} // namespace U1PageBridge
} // namespace GUI
} // namespace Slic3r
