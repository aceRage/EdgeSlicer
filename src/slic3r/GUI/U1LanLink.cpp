#include "U1LanLink.hpp"

#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/MoonrakerWs.hpp"
#include "slic3r/Utils/PrinterStorage.hpp"

#include <algorithm>
#include <chrono>
#include <future>

namespace Slic3r {
namespace GUI {

using json = nlohmann::json;
using U1Page::Answer;

namespace {

constexpr size_t ANSWER_LIMIT = 16 * 1024 * 1024; // a long file list, a page of time-lapse pictures

// "error": { "code", "message" } of an answer, as what the printer said.
Answer refused(const json& error, const std::string& otherwise)
{
    const bool        object  = error.is_object();
    const std::string message = object && error.contains("message") && error["message"].is_string() ? error["message"].get<std::string>() : otherwise;
    const bool        unknown = object && error.contains("code") && error["code"].is_number_integer() && error["code"].get<long long>() == -32601;
    return Answer::bad(unknown ? Answer::Kind::NoMethod : Answer::Kind::Refused, message);
}

std::string plain(const json& value) { return value.is_string() ? value.get<std::string>() : value.dump(); }

} // namespace

// Without a serial number of its own a printer is in the list by its address.
std::string U1LanLink::serial() const { return m_device.id == m_device.ip ? std::string() : m_device.id; }
std::string U1LanLink::address() const { return SnapmakerLan::base_url(m_device); }

Answer U1LanLink::request(const std::string& method, const json& params, int timeout_s)
{
    return method.compare(0, 7, "camera.") == 0 ? over_socket(method, params, timeout_s) : over_http(method, params, timeout_s);
}

Answer U1LanLink::over_http(const std::string& method, const json& params, int timeout_s) const
{
    // "printer.objects.query" is /printer/objects/query; what does something is a POST.
    std::string path = method;
    std::replace(path.begin(), path.end(), '.', '/');
    const bool  post = method.compare(0, 14, "printer.print.") == 0 || method == "printer.gcode.script";
    std::string query;
    const auto  add = [&query](const std::string& key, const json& value) {
        query += (query.empty() ? "?" : "&") + Http::url_encode(key);
        if (!value.is_null())
            query += "=" + Http::url_encode(plain(value));
    };
    for (const auto& p : params.items())
        if (method == "printer.objects.query" && p.key() == "objects")
            for (const auto& object : p.value().items())
                add(object.key(), nullptr);
        else
            add(p.key(), p.value());

    const std::string url  = address() + "/" + path + query;
    auto              http = post ? Http::post(url) : Http::get(url);
    http.tls_policy(Http::TlsPolicy::PrintHost); // printer: keep accepting self-signed certificates
    if (post) // everything is in the query, but without a body curl waits for one
        http.header("Content-Type", "application/json").set_post_body(std::string("{}"));
    Answer answer = Answer::bad(Answer::Kind::Silent, {});
    http.timeout_connect(5)
        .timeout_max(timeout_s)
        .size_limit(ANSWER_LIMIT)
        .on_error([&answer](std::string body, std::string error, unsigned status) {
            // None at all, or a proxy on the printer that gave up waiting: what was asked may still run.
            if (status == 0 || (status >= 502 && status <= 504)) {
                answer = Answer::bad(Answer::Kind::Silent, error);
                return;
            }
            const json j = json::parse(body, nullptr, false);
            answer       = refused(j.is_object() && j.contains("error") ? j["error"] : json(), error.empty() ? "HTTP " + std::to_string(status) : error);
        })
        .on_complete([&answer](std::string body, unsigned) {
            const json j = json::parse(body, nullptr, false);
            if (j.is_object() && j.contains("result"))
                answer = Answer::good(j["result"]);
            else
                answer = refused(j.is_object() && j.contains("error") ? j["error"] : json(), "not a Moonraker answer");
        })
        .perform_sync();
    return answer;
}

Answer U1LanLink::over_socket(const std::string& method, const json& params, int timeout_s) const
{
    // Shared with the handlers: the connection's own thread may still hold them when this gives up.
    struct Waiting
    {
        std::promise<Answer> promise;
        std::atomic<bool>    done { false };
        void give(Answer a)
        {
            if (!done.exchange(true))
                promise.set_value(std::move(a));
        }
    };
    const auto waiting = std::make_shared<Waiting>();
    auto       future  = waiting->promise.get_future();
    const auto socket  = MoonrakerWs::create();
    socket->set_handlers(
        [waiting](const std::string& text) {
            const json j = json::parse(text, nullptr, false);
            if (!j.is_object() || !j.contains("id") || j["id"] != 1)
                return; // one of the printer's notices
            waiting->give(j.contains("error") ? refused(j["error"], "error") : Answer::good(j.contains("result") ? j["result"] : json()));
        },
        [waiting](const std::string& why) { waiting->give(Answer::bad(Answer::Kind::Silent, why)); });

    std::string error;
    Answer      answer = Answer::bad(Answer::Kind::Silent, {});
    if (!socket->connect(SnapmakerLan::host_of(m_device.ip), m_device.port > 0 ? m_device.port : 80, std::min(timeout_s, 5) * 1000, timeout_s * 1000, error)) {
        answer.error = error;
        return answer;
    }
    if (socket->send(json { { "jsonrpc", "2.0" }, { "method", method }, { "params", params }, { "id", 1 } }.dump()) &&
        future.wait_for(std::chrono::seconds(timeout_s)) == std::future_status::ready)
        answer = future.get();
    socket->close();
    return answer;
}

std::string U1LanLink::picture(const std::string& path, std::string& error, size_t limit)
{
    std::string out;
    auto        http = Http::get(address() + "/" + PrinterStorage::encode_path(path));
    http.tls_policy(Http::TlsPolicy::PrintHost)
        .timeout_connect(3)
        .timeout_max(10)
        .size_limit(limit)
        .on_error([&error](std::string, std::string why, unsigned status) { error = why.empty() ? "HTTP " + std::to_string(status) : why; })
        .on_complete([&out](std::string body, unsigned) { out = std::move(body); })
        .perform_sync();
    return out;
}

} // namespace GUI
} // namespace Slic3r
