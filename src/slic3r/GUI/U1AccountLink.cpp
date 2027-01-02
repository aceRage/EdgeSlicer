#include "U1AccountLink.hpp"

#include "I18N.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <atomic>

namespace Slic3r {
namespace GUI {

using json = nlohmann::json;
using U1Page::Answer;
using SnapmakerCloudRoute::Sent;

namespace {

// Every answer makes a detour over the broker.
constexpr int LEAST_S = 10;

// What is known to work this way (EdgeSlicerRS asks the same). Anything else stays here.
bool carried(const std::string& method)
{
    static const char* const all[] = { "machine.system_info", "printer.info",        "printer.objects.list", "printer.objects.query", "server.files.metadata",
                                       "printer.gcode.script", "printer.print.pause", "printer.print.resume", "printer.print.cancel" };
    return std::any_of(std::begin(all), std::end(all), [&method](const char* m) { return method == m; });
}

} // namespace

Answer U1AccountLink::request(const std::string& method, const json& params, int timeout_s)
{
    if (!carried(method))
        return Answer::bad(Answer::Kind::NoMethod, _u8L("This printer cannot do that from here."));
    const auto why = [this]() {
        const std::string said = m_session->why();
        return said.empty() ? _u8L("The printer did not answer through Snapmaker's broker.") : said;
    };
    // Signed out meanwhile, or the session is over.
    if (m_serial.empty() || m_session->serial() != m_serial)
        return Answer::bad(Answer::Kind::Unsent, why());
    json reply;
    switch (m_session->request(m_serial, method, params, std::max(timeout_s, LEAST_S) * 1000, reply)) {
    case Sent::Refused: return Answer::bad(Answer::Kind::Unsent, why());
    case Sent::NoAnswer: return Answer::bad(Answer::Kind::Silent, why());
    case Sent::Answered: break;
    }
    static std::atomic<bool> first_told { false };
    if (method == "printer.objects.query" && reply.is_object() && !reply.contains("error") && !first_told.exchange(true))
        BOOST_LOG_TRIVIAL(info) << "U1AccountLink: first reading for the Device page through the Snapmaker account";
    if (!reply.is_object() || !reply.contains("error"))
        return Answer::good(reply.is_object() && reply.contains("data") ? reply["data"] : json());
    const json& error   = reply["error"];
    const bool  object  = error.is_object();
    const bool  unknown = object && error.contains("code") && error["code"].is_number_integer() && error["code"].get<long long>() == -32601;
    std::string said    = object && error.contains("message") && error["message"].is_string() ? error["message"].get<std::string>() : error.dump();
    return Answer::bad(unknown ? Answer::Kind::NoMethod : Answer::Kind::Refused, std::move(said));
}

std::string U1AccountLink::picture(const std::string&, std::string& error, size_t)
{
    error = _u8L("Needs the printer on your network.");
    return {};
}

} // namespace GUI
} // namespace Slic3r
