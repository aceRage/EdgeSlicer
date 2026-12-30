#include "CrealityPrint.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "CrealityPrintModel.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <sstream>
#include <exception>
#include <thread>
#include <boost/format.hpp>
#include <boost/foreach.hpp>
#include <boost/log/trivial.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/asio.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/nowide/convert.hpp>

#include <curl/curl.h>
#include <wx/progdlg.h>

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/format.hpp"
#include "Http.hpp"
#include "libslic3r/AppConfig.hpp"
#include "Bonjour.hpp"
#include "slic3r/GUI/BonjourDialog.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <cstdlib>
#include <iostream>
#include <string>

#include <fstream>
#include <nlohmann/json.hpp>
using json = nlohmann::json;
using std::to_string;

namespace beast = boost::beast;
namespace http = beast::http;
namespace websocket = beast::websocket;
namespace net = boost::asio;
using tcp = boost::asio::ip::tcp;

namespace fs = boost::filesystem;
namespace pt = boost::property_tree;

namespace Slic3r {

CrealityPrint::CrealityPrint(DynamicPrintConfig* config) : 
    m_host(config->opt_string("print_host")), 
    m_web_ui(config->opt_string("print_host_webui")),
    m_cafile(config->opt_string("printhost_cafile")),
    m_port(config->opt_string("printhost_port")),
    m_apikey(config->opt_string("printhost_apikey")),
    m_ssl_revoke_best_effort(config->opt_bool("printhost_ssl_ignore_revoke")),
    m_printer_model(config->opt_string("printer_model"))
{}

const char* CrealityPrint::get_name() const { return "Creality Print"; }

std::string CrealityPrint::get_host() const {
    return m_host;
}
void  CrealityPrint::set_auth(Http& http) const
{
    http.header("Authorization", "Bearer " + m_apikey);
    if (!m_cafile.empty()) {
        http.ca_file(m_cafile);
    }
}

wxString CrealityPrint::get_test_ok_msg() const { return _(L("Connected to CrealityPrint successfully!")); }

wxString CrealityPrint::get_test_failed_msg(wxString& msg) const
{
    return GUI::format_wxstr("%s: %s", _L("Could not connect to CrealityPrint"), msg.Truncate(256));
}

bool CrealityPrint::test(wxString& msg) const
{ 
    bool res = true;
    const char* name = get_name();
    auto url = make_url("info");

    BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Get version at: %2%") % name % Http::url_for_log(url);
    // Here we do not have to add custom "Host" header - the url contains host filled by user and libCurl will set the header by itself.
    auto http = Http::get(std::move(url));
    apply_tls(http); // not verified unless the printer has a CA file (printhost_cafile)
    set_auth(http);
    http.on_error([&](std::string body, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error getting version: %2%, HTTP %3%, body: `%4%`") % name % error % status %
                                            body;
            res = false;
            msg = format_error(body, error, status);
        })
        .on_complete([&, this](std::string body, unsigned) {
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: Got version: %2%") % name % body;
            const std::string model = CrealityPrintModel::parse_model_from_info(body);
            if (!model.empty()) {
                m_model = model;
                BOOST_LOG_TRIVIAL(info) << boost::format("%1%: Detected model: %2%") % name % m_model;
            }
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
        .on_ip_resolve([&](std::string address) {
            // Workaround for Windows 10/11 mDNS resolve issue, where two mDNS resolves in succession fail.
            // Remember resolved address to be reused at successive REST API call.
            msg = GUI::from_u8(address);
        })
#endif // WIN32
        .perform_sync();

    return res;
}

PrintHostPostUploadActions CrealityPrint::get_post_upload_actions() const {
    return PrintHostPostUploadAction::StartPrint; 
}

bool CrealityPrint::upload(PrintHostUpload upload_data, ProgressFn prorgess_fn, ErrorFn error_fn, InfoFn info_fn) const
{   
    m_uploaded_not_started = false;
    const char* name = get_name();
    const auto upload_filename = upload_data.upload_path.filename();
    const auto upload_parent_path = upload_data.upload_path.parent_path();
    wxString test_msg;
    if (!test(test_msg)) {
        error_fn(std::move(test_msg));
        return false;
    }

    bool res = true;
    const auto safe_upload_filename = safe_filename(upload_filename.string());
    // Only encode the URL path segment; keep the multipart filename and start-print path as the stored filename.
    auto url = make_url("upload/" + Http::url_encode(safe_upload_filename));

    auto  http = Http::post(url); // std::move(url));
    apply_tls(http); // not verified unless the printer has a CA file (printhost_cafile)
    set_auth(http);
    // Upstream Orca #14089: CFS-capable models reject (or ignore) the multipart path field.
    if (!CrealityPrintModel::omit_upload_path(effective_model()))
        http.form_add("path", upload_parent_path.string());
    http.form_add_file("file", upload_data.source_path.string(), safe_upload_filename)

        .on_complete([&](std::string body, unsigned status) {
            BOOST_LOG_TRIVIAL(debug) << boost::format("%1%: File uploaded: HTTP %2%: %3%") % name % status % body;

            if (upload_data.post_action == PrintHostPostUploadAction::StartPrint && CrealityPrintModel::is_k3(effective_model())) {
                // The progress function is also how the queue tells a running job to stop. 99 %: the file
                // is over, the print is not started yet, so the job is neither done nor past cancelling.
                auto tell_queue = [&prorgess_fn](bool cancel) {
                    const std::string none;
                    prorgess_fn(Http::Progress(0, 0, 100, 99, none), cancel);
                    return cancel;
                };
                K3StartOutcome started;
                try {
                    started = start_k3_print(m_host, safe_upload_filename, upload_data.extended_info, [&tell_queue] { return tell_queue(false); });
                } catch (const std::exception &e) {
                    BOOST_LOG_TRIVIAL(error) << "CrealityPrint: Error starting the K3 print: " << e.what();
                    started.error = e.what();
                }
                res = started.result == K3StartOutcome::Result::Started;
                m_uploaded_not_started = !res && started.result != K3StartOutcome::Result::Cancelled;
                switch (started.result) {
                case K3StartOutcome::Result::Started: break;
                case K3StartOutcome::Result::Cancelled: tell_queue(true); break;
                case K3StartOutcome::Result::NoFolder:
                    error_fn(_L("The file was uploaded, but the printer did not say where it is stored, so the print was not started. "
                                "Start it from the printer's screen."));
                    break;
                case K3StartOutcome::Result::SendFailed:
                    error_fn(GUI::format_wxstr(_L("The file was uploaded, but the print could not be started (%1%). Start it from the "
                                                  "printer's screen."),
                                               wxString::FromUTF8(started.error)));
                    break;
                }
            } else if (upload_data.post_action == PrintHostPostUploadAction::StartPrint) {
                wxString errormsg;
                if (!start_print(errormsg, safe_upload_filename, upload_data.extended_info)) {
                    error_fn(std::move(errormsg));
                    res = false;
                }
            }
        })
        .on_error([&](std::string body, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(error) << boost::format("%1%: Error uploading file to %2%: %3%, HTTP %4%, body: `%5%`") % name % Http::url_for_log(url) % error %
                                            status % body;
            error_fn(format_error(body, error, status));
            res = false;
        })
        .on_progress([&](Http::Progress progress, bool& cancel) {
            prorgess_fn(std::move(progress), cancel);
            if (cancel) {
                // Upload was canceled
                BOOST_LOG_TRIVIAL(info) << name << ": Upload canceled";
                res = false;
            }
        })
#ifdef WIN32
        .ssl_revoke_best_effort(m_ssl_revoke_best_effort)
#endif
        .perform_sync();
    return res;
}

std::string CrealityPrint::make_url(const std::string &path) const
{
    if (m_host.find("http://") == 0 || m_host.find("https://") == 0) {
        if (m_host.back() == '/') {
            return (boost::format("%1%%2%") % m_host % path).str();
        } else {
            return (boost::format("%1%/%2%") % m_host % path).str();
        }
    } else {
        return (boost::format("http://%1%/%2%") % m_host % path).str();
    }
}

std::string CrealityPrint::safe_filename(const std::string &filename) const
{
    std::string safe_filename = filename;
    std::replace(safe_filename.begin(), safe_filename.end(), ' ', '_');

    return safe_filename;
}

struct CrealityWsClient::Impl
{
    net::io_context                                            ioc;
    std::unique_ptr<websocket::stream<beast::tcp_stream>>      ws;
    int                                                        step_ms  = 5000;
    int                                                        total_ms = 0;
    size_t                                                     max_message = 1024 * 1024;
    std::chrono::steady_clock::time_point                      start    = std::chrono::steady_clock::now();
    std::atomic<bool>                                          open { false };
    bool                                                       timed_out = false;
    std::atomic<bool>                                          cancelled { false };

    int remaining() const
    {
        if (total_ms <= 0)
            return step_ms;
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        const auto left    = static_cast<long long>(total_ms) - static_cast<long long>(elapsed);
        return left > 0 ? static_cast<int>(left) : 0;
    }

    int budget() const
    {
        if (total_ms <= 0)
            return std::max(1, step_ms);
        return std::max(0, std::min(step_ms, remaining()));
    }

    // Always drain after cancel: a queued handler must run before the caller's
    // stack locals (ec, done, results, flat_buffer) go out of scope.
    template<class Cancel> bool run(bool &done, int timeout_ms, Cancel on_timeout)
    {
        auto drain = [this]() {
            ioc.restart();
            ioc.run();
        };
        if (timeout_ms <= 0 || cancelled.load()) {
            on_timeout();
            drain();
            timed_out = timeout_ms <= 0;
            open.store(false);
            return false;
        }
        ioc.restart();
        ioc.run_for(std::chrono::milliseconds(timeout_ms));
        if (done && !cancelled.load())
            return true;
        on_timeout();
        drain();
        timed_out = !cancelled.load();
        open.store(false);
        return false;
    }

    void cancel_socket()
    {
        if (!ws)
            return;
        beast::error_code ignore;
        beast::get_lowest_layer(*ws).socket().cancel(ignore);
        beast::get_lowest_layer(*ws).socket().close(ignore);
    }

    bool fail(std::string &error, const char *step, const beast::error_code &ec)
    {
        if (cancelled.load())
            error = std::string(step) + ": cancelled";
        else if (timed_out)
            error = std::string(step) + ": timed out";
        else
            error = std::string(step) + ": " + ec.message();
        timed_out = false;
        open.store(false);
        return false;
    }

    // False = do not start an async op (no handler, nothing to drain).
    bool ready_to_start(const char *step, std::string &error)
    {
        if (cancelled.load()) {
            open.store(false);
            error = std::string(step) + ": cancelled";
            return false;
        }
        if (budget() <= 0) {
            timed_out = true;
            fail(error, step, {});
            return false;
        }
        return true;
    }
};

CrealityWsClient::CrealityWsClient(int step_timeout_ms, int total_timeout_ms) : m(std::make_unique<Impl>())
{
    m->step_ms  = std::max(1, step_timeout_ms);
    m->total_ms = std::max(0, total_timeout_ms);
    m->start    = std::chrono::steady_clock::now();
}

CrealityWsClient::~CrealityWsClient() { close(); }

bool CrealityWsClient::is_open() const { return m && m->open.load(); }

bool CrealityWsClient::is_cancelled() const { return m && m->cancelled.load(); }

int CrealityWsClient::remaining_ms() const { return m ? m->remaining() : 0; }

void CrealityWsClient::set_step_timeout(int ms) { m->step_ms = std::max(1, ms); }

void CrealityWsClient::set_max_message(size_t bytes) { m->max_message = bytes; }

void CrealityWsClient::cancel()
{
    if (!m)
        return;
    m->cancelled.store(true);
    net::post(m->ioc, [impl = m.get()] { impl->cancel_socket(); });
}

bool CrealityWsClient::open(const std::string &host_url, const std::string &port, std::string &error)
{
    // Agent test mode: no printer connection.
    if (Slic3r::AgentTestMode::refuse_url(host_url, "Creality websocket connection")) {
        error = Slic3r::AgentTestMode::refusal("Creality websocket connection");
        return false;
    }
    close();
    std::string host = CrealityPrintModel::ws_host(host_url);
    if (host.empty()) {
        error = "empty print_host";
        return false;
    }

    m->timed_out = false;
    // A total budget is measured from construction so an already-expired client
    // fails in ready_to_start() instead of resetting the clock here.
    if (m->total_ms <= 0)
        m->start = std::chrono::steady_clock::now();
    if (!m->ready_to_start("open", error))
        return false;

    m->ws = std::make_unique<websocket::stream<beast::tcp_stream>>(m->ioc);
    m->ws->read_message_max(m->max_message);
    m->ws->set_option(websocket::stream_base::decorator([](websocket::request_type &req) {
        req.set(http::field::user_agent, std::string(BOOST_BEAST_VERSION_STRING) + " creality-ws");
    }));

    beast::error_code ec;
    bool              done = false;

    boost::system::error_code addr_ec;
    const auto                addr = net::ip::make_address(host, addr_ec);
    unsigned short            port_num = 0;
    {
        char *     end = nullptr;
        const long p   = std::strtol(port.c_str(), &end, 10);
        if (end != port.c_str() && *end == '\0' && p > 0 && p <= 65535)
            port_num = static_cast<unsigned short>(p);
    }

    if (!addr_ec && port_num != 0) {
        // Literal IP: skip getaddrinfo. resolver.cancel() cannot interrupt it.
        if (!m->ready_to_start("connect", error))
            return false;
        const tcp::endpoint ep(addr, port_num);
        done = false;
        beast::get_lowest_layer(*m->ws).socket().async_connect(ep, [&](const beast::error_code &e) {
            ec   = e;
            done = true;
        });
        if (!m->run(done, m->budget(), [&] { m->cancel_socket(); }) || ec)
            return m->fail(error, "connect", ec);
    } else {
        if (!m->ready_to_start("resolve", error))
            return false;
        tcp::resolver               resolver(m->ioc);
        tcp::resolver::results_type results;
        done = false;
        resolver.async_resolve(host, port, [&](const beast::error_code &e, tcp::resolver::results_type r) {
            ec      = e;
            results = std::move(r);
            done    = true;
        });
        if (!m->run(done, m->budget(), [&] { resolver.cancel(); }) || ec)
            return m->fail(error, "resolve", ec);

        if (!m->ready_to_start("connect", error))
            return false;
        done = false;
        beast::get_lowest_layer(*m->ws).async_connect(results, [&](const beast::error_code &e, const tcp::endpoint &) {
            ec   = e;
            done = true;
        });
        if (!m->run(done, m->budget(), [&] { m->cancel_socket(); }) || ec)
            return m->fail(error, "connect", ec);
    }

    try {
        host += ':' + std::to_string(beast::get_lowest_layer(*m->ws).socket().remote_endpoint().port());
    } catch (...) { host += ":9999"; }

    if (!m->ready_to_start("handshake", error))
        return false;
    done = false;
    m->ws->async_handshake(host, "/", [&](const beast::error_code &e) {
        ec   = e;
        done = true;
    });
    if (!m->run(done, m->budget(), [&] { m->cancel_socket(); }) || ec)
        return m->fail(error, "handshake", ec);

    // K1-family firmware requires TEXT-mode WebSocket frames; K2-family accepts both.
    m->ws->text(true);
    m->open.store(true);
    return true;
}

bool CrealityWsClient::write(const std::string &payload, std::string &error)
{
    if (!m || !m->open || !m->ws) {
        error = "not connected";
        return false;
    }
    if (!m->ready_to_start("write", error))
        return false;
    beast::error_code ec;
    bool              done = false;
    m->ws->async_write(net::buffer(payload), [&](const beast::error_code &e, std::size_t) {
        ec   = e;
        done = true;
    });
    if (!m->run(done, m->budget(), [&] { m->cancel_socket(); }) || ec)
        return m->fail(error, "write", ec);
    return true;
}

bool CrealityWsClient::read_once(std::string &out, std::string &error)
{
    if (!m || !m->open || !m->ws) {
        error = "not connected";
        return false;
    }
    if (!m->ready_to_start("read", error))
        return false;
    beast::flat_buffer buffer;
    beast::error_code  ec;
    bool               done = false;
    m->ws->async_read(buffer, [&](const beast::error_code &e, std::size_t) {
        ec   = e;
        done = true;
    });
    if (!m->run(done, m->budget(), [&] { m->cancel_socket(); }) || ec)
        return m->fail(error, "read", ec);
    out = beast::buffers_to_string(buffer.data());
    return true;
}

bool CrealityWsClient::read_until(const std::string &expected_key, std::string &out, std::string &error)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(m->budget());
    while (std::chrono::steady_clock::now() < until) {
        std::string frame;
        if (!read_once(frame, error))
            return false;
        if (frame.find("heart_beat") != std::string::npos) {
            std::string wr_err;
            write("ok", wr_err);
            continue;
        }
        if (frame.find(expected_key) != std::string::npos) {
            out = std::move(frame);
            return true;
        }
    }
    error = "read: no '" + expected_key + "' before deadline";
    return false;
}

void CrealityWsClient::close()
{
    if (!m || !m->ws)
        return;
    if (m->open.load() && !m->cancelled.load() && m->budget() > 0) {
        beast::error_code ec;
        bool              done = false;
        m->ws->async_close(websocket::close_code::normal, [&](const beast::error_code &e) {
            ec   = e;
            done = true;
        });
        m->run(done, std::min(1000, m->budget()), [&] { m->cancel_socket(); });
    } else {
        m->cancel_socket();
        m->ioc.restart();
        m->ioc.run();
    }
    m->cancel_socket();
    m->open.store(false);
    m->ws.reset();
    m->ioc.restart();
    m->ioc.poll();
}

std::string CrealityPrint::effective_model() const { return CrealityPrintModel::resolve_model(m_model, m_printer_model); }

bool CrealityPrint::fetch_info(const std::string &host, std::string &body, std::string &error, int timeout_s)
{
    if (host.empty()) {
        error = "empty print_host";
        return false;
    }
    std::string url = host;
    if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)
        url = "http://" + url;
    if (!url.empty() && url.back() == '/')
        url.pop_back();
    url += "/info";

    bool        ok        = false;
    const int   wait      = std::max(1, timeout_s);
    auto        http      = Http::get(std::move(url));
    http.tls_policy(Http::TlsPolicy::PrintHost)
        .timeout_connect(wait)
        .timeout_max(wait)
        .size_limit(512 * 1024)
        .on_error([&](std::string reply, std::string err, unsigned status) {
            error = err.empty() ? ("HTTP " + std::to_string(status)) : err;
            if (!reply.empty())
                body = std::move(reply);
        })
        .on_complete([&](std::string reply, unsigned) {
            body = std::move(reply);
            ok   = true;
        })
        .perform_sync();
    if (!ok && error.empty())
        error = "no answer";
    return ok;
}

std::string CrealityPrint::query_boxes_info(const std::string &host, int timeout_s, CrealityWsClient *session)
{
    const int                         budget_ms = std::max(1, timeout_s) * 1000;
    std::unique_ptr<CrealityWsClient> owned;
    CrealityWsClient                 *ws = session;
    if (!ws) {
        owned = std::make_unique<CrealityWsClient>(budget_ms, budget_ms);
        ws    = owned.get();
    }
    std::string err;
    if (!ws->open(host, "9999", err)) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrint: boxsInfo open failed: " << err;
        return {};
    }
    const json boxs_query = {{"method", "get"}, {"params", {{"boxsInfo", 1}}}};
    if (!ws->write(to_string(boxs_query), err)) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrint: boxsInfo write failed: " << err;
        return {};
    }
    std::string result;
    if (!ws->read_until("boxsInfo", result, err)) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrint: boxsInfo read failed: " << err;
        return {};
    }
    ws->close();
    return result;
}

std::string CrealityPrint::query_boxes_info(int timeout_s) const { return query_boxes_info(m_host, timeout_s); }

namespace {

int ms_until(std::chrono::steady_clock::time_point when)
{
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(when - std::chrono::steady_clock::now()).count();
    return left > 0 ? static_cast<int>(left) : 0;
}

// The next message that is not a heartbeat, before `deadline`. False when the time is up or the
// printer hung up; a read that runs out of time ends the connection (CrealityWsClient), so a caller
// that wants to ask again opens a new one.
bool read_message(CrealityWsClient &ws, std::chrono::steady_clock::time_point deadline, std::string &frame)
{
    std::string err;
    for (;;) {
        const int left = ms_until(deadline);
        if (left <= 0)
            return false;
        ws.set_step_timeout(left);
        if (!ws.read_once(frame, err))
            return false;
        if (frame.find("heart_beat") == std::string::npos)
            return true;
        ws.write("ok", err);
    }
}

} // namespace

std::map<std::string, std::string> CrealityPrint::query_ws_gets(const std::string &host, int timeout_ms, const std::vector<std::string> &keys,
                                                                size_t required, const std::string &port)
{
    std::map<std::string, std::string> out;
    CrealityWsClient                   ws(timeout_ms, timeout_ms);
    std::string                        err;
    if (!ws.open(host, port, err)) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrint: K3 query open failed: " << err;
        return out;
    }
    for (const std::string &key : keys) {
        json query;
        query["method"]      = "get";
        query["params"][key] = 1;
        if (!ws.write(query.dump(), err)) {
            BOOST_LOG_TRIVIAL(warning) << "CrealityPrint: K3 query " << key << " write failed: " << err;
            return out;
        }
    }
    auto        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ws.remaining_ms());
    bool        settling = false;
    std::string frame;
    while (out.size() < keys.size() && read_message(ws, deadline, frame)) {
        for (const std::string &key : keys)
            if (frame.find('"' + key + '"') != std::string::npos)
                out[key] = frame;
        size_t have = 0;
        for (size_t i = 0; i < keys.size() && i < required; ++i)
            have += out.count(keys[i]);
        if (!settling && have >= std::min(required, keys.size())) {
            settling = true;
            deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(500));
        }
    }
    ws.close();
    return out;
}

CrealityPrintModel::K3FileListReply CrealityPrint::query_k3_file_list(const std::string &host, int timeout_ms, int form_ms,
                                                                      const std::string &port)
{
    CrealityPrintModel::K3FileListReply out;
    CrealityWsClient                    ws(timeout_ms, timeout_ms);
    std::string                         err;
    ws.set_max_message(CrealityPrintModel::K3_FILE_LIST_MAX_BYTES);
    if (!ws.open(host, port, err)) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrint: K3 file list open failed: " << err;
        return out;
    }
    const json query = {{"method", "get"}, {"params", {{"reqGcodeFile", 1}, {"reqGcodeList", 1}}}};
    if (!ws.write(query.dump(), err)) {
        BOOST_LOG_TRIVIAL(warning) << "CrealityPrint: K3 file list write failed: " << err;
        return out;
    }
    auto        deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ws.remaining_ms());
    bool        settling = false;
    std::string frame;
    while (read_message(ws, deadline, frame)) {
        if (frame.find("retGcodeFileInfo") == std::string::npos)
            continue;
        const CrealityPrintModel::FileListForms forms = CrealityPrintModel::file_list_forms(frame);
        if (forms.older)
            out.older = frame;
        if (forms.newer) {
            out.newer = frame;
            std::string form;
            CrealityPrintModel::gcode_dir_from_file_list(frame, &form);
            if (form == "retGcodeFileInfo2")
                break;
        }
        if (!settling && (forms.newer || forms.older)) {
            settling = true;
            deadline = std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(form_ms));
        }
    }
    ws.close();
    return out;
}

CrealityPrint::K3StartOutcome CrealityPrint::start_k3_print(const std::string &host, const std::string &filename,
                                                            const std::map<std::string, std::string> &extended_info,
                                                            const std::function<bool()> &cancelled,
                                                            const CrealityPrintModel::K3WaitTimes &times, const std::string &port)
{
    using steady = std::chrono::steady_clock;
    K3StartOutcome out;
    const auto     begun = steady::now();
    auto           pause = [&cancelled](int ms) {
        const auto until = steady::now() + std::chrono::milliseconds(ms);
        for (;;) {
            if (cancelled && cancelled())
                return false;
            const int left = ms_until(until);
            if (left <= 0)
                return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min(left, 200)));
        }
    };
    out.file = CrealityPrintModel::k3_wait_for_upload(
        filename, times,
        [&host, &port, &times](int ms) {
            const CrealityPrintModel::K3FileListReply reply = query_k3_file_list(host, ms, times.form_ms, port);
            BOOST_LOG_TRIVIAL(info) << "CrealityPrint: K3 file list: retGcodeFileInfo2 " << (reply.newer.empty() ? "no" : "yes") << " ("
                                    << reply.newer.size() << " bytes), retGcodeFileInfo " << (reply.older.empty() ? "no" : "yes") << " ("
                                    << reply.older.size() << " bytes)";
            return reply;
        },
        pause,
        [begun] { return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - begun).count()); });
    BOOST_LOG_TRIVIAL(info) << "CrealityPrint: K3 folder '" << out.file.dir << "' from "
                            << (out.file.form.empty() ? std::string("nothing") : out.file.form) << "; uploaded file "
                            << (out.file.listed ? "listed" : "not listed") << " after " << out.file.polls << " question(s)"
                            << (out.file.cancelled ? "; cancelled" : "");
    if (out.file.cancelled) {
        out.result = K3StartOutcome::Result::Cancelled;
        return out;
    }
    const std::string path = CrealityPrintModel::gcode_path_in_dir(out.file.dir, filename);
    if (path.empty()) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrint: K3 print not started, "
                                 << (out.file.answered ? "the file list named no folder" : "the printer sent no file list");
        out.result = K3StartOutcome::Result::NoFolder;
        return out;
    }

    const std::vector<std::string> commands = CrealityPrintModel::start_print_commands(path, extended_info);
    CrealityWsClient               ws(5000);
    if (!ws.open(host, port, out.error)) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrint: K3 start open failed: " << out.error;
        return out;
    }
    for (const std::string &cmd : commands) {
        if (!ws.write(cmd, out.error)) {
            BOOST_LOG_TRIVIAL(error) << "CrealityPrint: K3 start write failed: " << out.error;
            return out;
        }
    }
    size_t mapped = 0;
    for (const auto &kv : extended_info)
        if (kv.first.compare(0, 11, "colorMatch_") == 0)
            ++mapped;
    if (commands.size() > 1)
        BOOST_LOG_TRIVIAL(info) << "CrealityPrint: K3 start sent: colorMatch + multiColorPrint, " << mapped << " mapped slot(s)";
    else
        BOOST_LOG_TRIVIAL(info) << "CrealityPrint: K3 start sent: opGcodeFile (no CFS mapping)";
    // Best effort, after everything is sent: the answer is only for the log.
    std::string reply;
    read_message(ws, steady::now() + std::chrono::seconds(2), reply);
    BOOST_LOG_TRIVIAL(info) << "CrealityPrint: K3 message after the start: " << CrealityPrintModel::reply_summary(reply);
    ws.close();
    out.error.clear();
    out.result = K3StartOutcome::Result::Started;
    return out;
}

bool CrealityPrint::start_print(wxString &msg, const std::string &filename, const std::map<std::string, std::string> &extended_info) const
{
    try {
        std::string gcode_path = CrealityPrintModel::gcode_path(effective_model(), filename);
        const std::vector<std::string> commands = CrealityPrintModel::start_print_commands(gcode_path, extended_info);

        std::string      err;
        CrealityWsClient ws(5000);
        if (!ws.open(m_host, "9999", err)) {
            BOOST_LOG_TRIVIAL(error) << "CrealityPrint: start_print open failed: " << err;
            msg = wxString::FromUTF8(err);
            return false;
        }

        // Two commands: colorMatch then multiColorPrint, fire-and-forget on one
        // socket (Orca / Creality Print). Do not wait for a colorMatch reply —
        // a timed read would cancel the Beast stream. Write failure is an error.
        // One command: plain opGcodeFile. Read the answer best-effort before
        // close, as the non-CFS start already did (OrcaSlicer #16794).
        for (const std::string &cmd : commands) {
            if (!ws.write(cmd, err)) {
                BOOST_LOG_TRIVIAL(error) << "CrealityPrint: start_print write failed: " << err;
                msg = wxString::FromUTF8(err);
                return false;
            }
        }
        if (commands.size() == 1) {
            std::string unused;
            ws.read_once(unused, err);
        }
        ws.close();
        return true;
    } catch (std::exception const &e) {
        BOOST_LOG_TRIVIAL(error) << "CrealityPrint: Error starting print: " << e.what();
        msg = wxString::FromUTF8(e.what());
        return false;
    }
}

}
