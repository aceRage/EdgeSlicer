#pragma once

// A Snapmaker U1 as its Moonraker answers on the LAN, in this process: on 127.0.0.1 only, an ephemeral port. It
// keeps what it was asked, sent and told to run, in order, so a test can say what reached "the printer" and when.

#include <boost/asio/ip/tcp.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/version.hpp>
#include <boost/beast/websocket.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class FakeU1Server
{
public:
    struct Setup
    {
        std::string serial { "FAKE0001" };
        std::string model { "Snapmaker U1" };
        std::string name { "Fake U1" };
        std::string state { "standby" }; // print_stats
        std::string file;                // the job print_stats names
        bool        product_info { true }; // false: any other Moonraker
        bool        login { false };
        bool        refuse_mapping { false }; // SET_PRINT_EXTRUDER_MAP answers 400
        std::vector<double> nozzles { 0.4, 0.4, 0.4, 0.4 };
        nlohmann::json      socket;  // what /websocket answers by method name; any other: -32601
        unsigned            broken { 0 }; // a printer.print.* or script call is carried out and then answers this status
        unsigned    start_answer { 200 }; // /printer/print/start: this status; 0 = the connection ends without an answer
        bool        start_prints { true }; // whether it prints, whatever it answered
    };

    FakeU1Server() : FakeU1Server(Setup()) {} // not a default argument: clang refuses a nested struct with initializers there
    explicit FakeU1Server(Setup setup) : m_setup(std::move(setup))
    {
        using tcp = boost::asio::ip::tcp;
        m_acceptor.open(tcp::v4());
        m_acceptor.bind({ boost::asio::ip::make_address("127.0.0.1"), 0 });
        m_acceptor.listen();
        m_port   = m_acceptor.local_endpoint().port();
        m_thread = std::thread([this] { serve(); });
    }
    ~FakeU1Server()
    {
        m_stopping = true;
        boost::asio::io_context      ioc;
        boost::asio::ip::tcp::socket wake { ioc };
        boost::system::error_code    ec;
        wake.connect(boost::asio::ip::tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), static_cast<unsigned short>(m_port)), ec);
        if (m_thread.joinable())
            m_thread.join();
    }

    int         port() const { return m_port; }
    std::string address() const { return "127.0.0.1:" + std::to_string(m_port); }

    // Everything that changed something on the printer, in order: "upload <name>", "script <text>", "start <name>".
    std::vector<std::string> actions() const { std::lock_guard<std::mutex> l(m_mutex); return m_actions; }
    // The methods asked over the websocket, in order.
    std::vector<std::string> calls() const { std::lock_guard<std::mutex> l(m_mutex); return m_calls; }
    std::string              last_upload() const { std::lock_guard<std::mutex> l(m_mutex); return m_last_upload; }
    void change(const std::function<void(Setup&)>& f) { std::lock_guard<std::mutex> l(m_mutex); f(m_setup); }
    // Called (on the server's thread) once an upload has been stored, before it is answered.
    std::function<void(Setup&)> after_upload;

private:
    static std::string unescape(const std::string& s)
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '%' && i + 2 < s.size()) {
                out += (char) std::stoi(s.substr(i + 1, 2), nullptr, 16);
                i += 2;
            } else
                out += s[i] == '+' ? ' ' : s[i];
        }
        return out;
    }
    static std::string query_value(const std::string& target, const std::string& key)
    {
        const size_t q = target.find(key + "=");
        if (q == std::string::npos)
            return {};
        const size_t from = q + key.size() + 1;
        const size_t end  = target.find('&', from);
        return unescape(target.substr(from, end == std::string::npos ? std::string::npos : end - from));
    }

    nlohmann::json status() const
    {
        using nlohmann::json;
        json s;
        s["print_stats"]    = { { "state", m_setup.state }, { "filename", m_setup.file }, { "message", "" } };
        s["display_status"] = { { "progress", 0.0 } };
        s["print_task_config"] = { { "filament_type", { "PLA", "PLA", "PETG", "PLA" } },
                                   { "filament_color_rgba", { "FF0000FF", "00FF00FF", "0000FFFF", "FFFFFFFF" } },
                                   { "filament_exist", { true, true, true, false } } };
        for (size_t i = 0; i < m_setup.nozzles.size(); ++i)
            s[i == 0 ? "extruder" : "extruder" + std::to_string(i)] = { { "temperature", 25.0 }, { "target", 0.0 }, { "nozzle_diameter", m_setup.nozzles[i] } };
        return s;
    }

    // {status, body}
    std::pair<unsigned, std::string> answer(const std::string& method, const std::string& target, const std::string& body)
    {
        using nlohmann::json;
        std::lock_guard<std::mutex> l(m_mutex);
        const std::string           path = target.substr(0, target.find('?'));
        if (path == "/access/info")
            return { 200, json{ { "result", { { "login_required", m_setup.login }, { "trusted", !m_setup.login } } } }.dump() };
        if (path == "/machine/system_info") {
            json sys = { { "cpu_info", json::object() } };
            if (m_setup.product_info)
                sys["product_info"] = { { "machine_type", m_setup.model }, { "serial_number", m_setup.serial }, { "device_name", m_setup.name } };
            return { 200, json{ { "result", { { "system_info", sys } } } }.dump() };
        }
        if (path == "/server/info")
            return { 200, json{ { "result", { { "klippy_state", "ready" }, { "klippy_connected", true } } } }.dump() };
        if (path == "/printer/info")
            return { 200, json{ { "result", { { "hostname", m_setup.name }, { "state", "ready" } } } }.dump() };
        if (path == "/printer/objects/query")
            return { 200, json{ { "result", { { "status", status() } } } }.dump() };
        if (method == "POST" && path == "/server/files/upload") {
            const size_t      at   = body.find("filename=\"");
            const std::string name = at == std::string::npos ? std::string() : body.substr(at + 10, body.find('"', at + 10) - at - 10);
            m_last_upload          = body;
            m_actions.push_back("upload " + name);
            m_uploaded = name;
            if (after_upload)
                after_upload(m_setup);
            return { 201, json{ { "result", { { "item", { { "path", name } } } } } }.dump() };
        }
        if (path == "/server/files/metadata" && !m_uploaded.empty())
            return { 200, json{ { "result", { { "size", (long long) m_last_upload.size() } } } }.dump() };
        if (method == "POST" && path == "/printer/gcode/script") {
            const std::string script = query_value(target, "script");
            m_actions.push_back("script " + script);
            if (m_setup.refuse_mapping && script.find("SET_PRINT_EXTRUDER_MAP") != std::string::npos)
                return { 400, json{ { "error", { { "code", 400 }, { "message", "mapping refused" } } } }.dump() };
            return { 200, json{ { "result", "ok" } }.dump() };
        }
        if (method == "POST" && path == "/printer/print/start") {
            const std::string name = query_value(target, "filename");
            m_actions.push_back("start " + name);
            if (m_setup.start_prints) {
                m_setup.file  = name;
                m_setup.state = "printing";
            }
            return { m_setup.start_answer, json{ { "result", "ok" } }.dump() };
        }
        if (path == "/printer/objects/list")
            return { 200, json{ { "result", { { "objects", { "extruder", "extruder1", "extruder2", "extruder3", "heater_bed", "fan", "fan_generic cavity_fan",
                                                             "led cavity_led", "print_task_config", "toolhead" } } } } }.dump() };
        if (path == "/server/files/list")
            return { 200, json{ { "result", { { { "path", "plate one.gcode" }, { "size", 1200 }, { "modified", 1700000000.5 } } } } }.dump() };
        if (method == "POST" && (path == "/printer/print/pause" || path == "/printer/print/resume" || path == "/printer/print/cancel")) {
            m_actions.push_back(path.substr(15));
            if (m_setup.broken != 0)
                return { m_setup.broken, "" };
            return { 200, json{ { "result", "ok" } }.dump() };
        }
        return { 404, json{ { "error", { { "code", 404 }, { "message", "Not Found" } } } }.dump() };
    }

    // One JSON-RPC call over the websocket, after a notice as the printer sends them all the time.
    template<class Request> void serve_socket(boost::asio::ip::tcp::socket socket, const Request& request)
    {
        boost::system::error_code                                       ec;
        boost::beast::websocket::stream<boost::asio::ip::tcp::socket>   ws(std::move(socket));
        boost::beast::flat_buffer                                       buffer;
        ws.accept(request, ec);
        if (ec)
            return;
        ws.write(boost::asio::buffer(std::string(R"({"jsonrpc":"2.0","method":"notify_proc_stat_update","params":[]})")), ec);
        ws.read(buffer, ec);
        if (ec)
            return;
        const nlohmann::json ask = nlohmann::json::parse(boost::beast::buffers_to_string(buffer.data()), nullptr, false);
        nlohmann::json       out = { { "jsonrpc", "2.0" }, { "id", ask.value("id", 0) } };
        {
            std::lock_guard<std::mutex> l(m_mutex);
            const std::string           method = ask.value("method", std::string());
            m_calls.push_back(method);
            if (m_setup.socket.is_object() && m_setup.socket.contains(method))
                out["result"] = m_setup.socket[method];
            else
                out["error"] = { { "code", -32601 }, { "message", "Method not found" } };
        }
        ws.write(boost::asio::buffer(out.dump()), ec);
        buffer.clear();
        ws.read(buffer, ec); // until the other side closes
    }

    void serve()
    {
        namespace beast = boost::beast;
        namespace http  = boost::beast::http;
        for (;;) {
            boost::asio::ip::tcp::socket socket { m_ioc };
            beast::error_code            ec;
            m_acceptor.accept(socket, ec);
            if (ec || m_stopping)
                return;
            beast::flat_buffer                       buffer;
            http::request_parser<http::string_body>  parser;
            parser.body_limit(boost::none);
            http::read_header(socket, buffer, parser, ec);
            if (ec)
                continue;
            if (parser.get()[http::field::expect] == "100-continue") {
                http::response<http::empty_body> go { http::status::continue_, parser.get().version() };
                http::write(socket, go, ec);
            }
            http::read(socket, buffer, parser, ec);
            if (ec)
                continue;
            if (beast::websocket::is_upgrade(parser.get())) {
                serve_socket(std::move(socket), parser.get());
                continue;
            }
            const auto reply = answer(std::string(parser.get().method_string()), std::string(parser.get().target()), parser.get().body());
            if (reply.first == 0)
                continue;
            http::response<http::string_body> response { http::status(reply.first), parser.get().version() };
            response.set(http::field::content_type, "application/json");
            response.keep_alive(false);
            response.body() = reply.second;
            response.prepare_payload();
            http::write(socket, response, ec);
            socket.shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
        }
    }

    Setup                          m_setup;
    int                            m_port { 0 };
    boost::asio::io_context        m_ioc;
    boost::asio::ip::tcp::acceptor m_acceptor { m_ioc };
    std::atomic<bool>              m_stopping { false };
    mutable std::mutex             m_mutex;
    std::vector<std::string>       m_actions, m_calls;
    std::string                    m_last_upload, m_uploaded;
    std::thread                    m_thread;
};
