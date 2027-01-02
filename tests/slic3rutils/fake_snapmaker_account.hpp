#pragma once

// Snapmaker's account service and its broker as the slicer meets them, in this process: an MQTT broker over mutual TLS on
// 127.0.0.1 with the printers behind it, and the service as a function. Certificates are made when a test runs and are
// worth nothing. Nothing in here checks anything by itself (Catch2's assertions are not for other threads): it keeps what
// it was asked, in order.

#include "slic3r/GUI/SnapmakerAccount.hpp"
#include "slic3r/Utils/MqttWire.hpp"

#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>

#include <nlohmann/json.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

// A certificate authority of its own (EC P-256, a day).
class TestCa
{
public:
    struct Issued { std::string cert, key; };

    TestCa() : m_key(new_key()), m_cert(make(m_key, nullptr, nullptr, "Test CA", "critical,CA:TRUE", nullptr)) {}
    ~TestCa()
    {
        X509_free(m_cert);
        EVP_PKEY_free(m_key);
    }
    TestCa(const TestCa&)            = delete;
    TestCa& operator=(const TestCa&) = delete;

    std::string pem() const { return to_pem(m_cert); }
    // `names`: "DNS:localhost,IP:127.0.0.1"; nullptr for a client.
    Issued issue(const char* names) const
    {
        EVP_PKEY* key  = new_key();
        X509*     cert = make(key, m_cert, m_key, "Test", "critical,CA:FALSE", names);
        Issued    out { to_pem(cert), to_pem(key) };
        X509_free(cert);
        EVP_PKEY_free(key);
        return out;
    }

private:
    static void must(bool ok)
    {
        if (!ok)
            throw std::runtime_error("making a test certificate failed");
    }
    static EVP_PKEY* new_key()
    {
        EVP_PKEY*     key = nullptr;
        EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
        must(ctx != nullptr && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_CTX_set_ec_paramgen_curve_nid(ctx, NID_X9_62_prime256v1) == 1 &&
             EVP_PKEY_keygen(ctx, &key) == 1);
        EVP_PKEY_CTX_free(ctx);
        return key;
    }
    static X509* make(EVP_PKEY* key, X509* issuer, EVP_PKEY* issuer_key, const char* name, const char* constraints, const char* names)
    {
        static std::atomic<long> serial { 1000 };
        X509*                    x = X509_new();
        X509_set_version(x, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(x), ++serial);
        X509_gmtime_adj(X509_getm_notBefore(x), -3600);
        X509_gmtime_adj(X509_getm_notAfter(x), 24 * 3600);
        X509_set_pubkey(x, key);
        X509_NAME_add_entry_by_txt(X509_get_subject_name(x), "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>(name), -1, -1, 0);
        X509_set_issuer_name(x, X509_get_subject_name(issuer != nullptr ? issuer : x));
        X509V3_CTX v3;
        X509V3_set_ctx_nodb(&v3);
        X509V3_set_ctx(&v3, issuer != nullptr ? issuer : x, x, nullptr, nullptr, 0);
        const auto extend = [&](int nid, const char* value) {
            X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &v3, nid, const_cast<char*>(value));
            must(ext != nullptr);
            X509_add_ext(x, ext, -1);
            X509_EXTENSION_free(ext);
        };
        extend(NID_basic_constraints, constraints);
        if (names != nullptr)
            extend(NID_subject_alt_name, names);
        must(X509_sign(x, issuer_key != nullptr ? issuer_key : key, EVP_sha256()) > 0);
        return x;
    }
    static std::string text(BIO* bio)
    {
        char*       data = nullptr;
        const long  size = BIO_get_mem_data(bio, &data);
        std::string out(data, size_t(size));
        BIO_free(bio);
        return out;
    }
    static std::string to_pem(X509* x)
    {
        BIO* bio = BIO_new(BIO_s_mem());
        PEM_write_bio_X509(bio, x);
        return text(bio);
    }
    static std::string to_pem(EVP_PKEY* key)
    {
        BIO* bio = BIO_new(BIO_s_mem());
        PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr);
        return text(bio);
    }

    EVP_PKEY* m_key;
    X509*     m_cert;
};

// One printer behind the broker.
struct AccountPrinter
{
    std::string           state { "standby" }, file;
    long long             size { 0 };      // of the file it fetched
    bool                  prints { true }; // a start does start
    std::set<std::string> silent;          // methods it takes and never answers
    std::set<std::string> late;            // methods it answers only with the next answer
    std::set<std::string> refuses;         // methods answered with an error
    std::set<std::string> unknown;         // methods its Moonraker does not have
    std::string           calls_itself;    // the serial number it names, "" = its own
};

class FakeBroker
{
    // First: clang wants a deduced return type before its first use.
    template<class F> auto locked(F f) const
    {
        std::lock_guard<std::mutex> l(m_mutex);
        return f();
    }

public:
    FakeBroker(const TestCa& ca, const char* names = "DNS:localhost,IP:127.0.0.1") : FakeBroker(ca.issue(names), ca.pem()) {}
    FakeBroker(const TestCa::Issued& own, const std::string& clients_ca)
    {
        namespace asio = boost::asio;
        m_tls.use_certificate_chain(asio::buffer(own.cert));
        m_tls.use_private_key(asio::buffer(own.key), asio::ssl::context::pem);
        m_tls.add_certificate_authority(asio::buffer(clients_ca));
        m_tls.set_verify_mode(asio::ssl::verify_peer | asio::ssl::verify_fail_if_no_peer_cert);
        m_acceptor.open(asio::ip::tcp::v4());
        m_acceptor.bind({ asio::ip::make_address("127.0.0.1"), 0 });
        m_acceptor.listen();
        m_port   = m_acceptor.local_endpoint().port();
        m_thread = std::thread([this] { accept(); });
    }
    ~FakeBroker()
    {
        m_stopping = true;
        boost::asio::io_context      io;
        boost::asio::ip::tcp::socket wake { io };
        boost::system::error_code    ec;
        wake.connect({ boost::asio::ip::make_address("127.0.0.1"), m_port }, ec);
        m_thread.join();
        hang_up();
        for (std::thread& t : m_serving)
            t.join();
    }

    unsigned short port() const { return m_port; }
    int            connections() const { return m_connections; } // that got their CONNACK
    bool           connected() const { return m_open > 0; }
    int            goodbyes() const { return m_goodbyes; }

    // "FAKE0001 printer.print.start", in the order they came.
    std::vector<std::string> asked() const { return locked([this] { return m_asked; }); }
    int count(const std::string& what) const
    {
        const auto all = asked();
        return int(std::count(all.begin(), all.end(), what));
    }
    nlohmann::json last(const std::string& what) const { return locked([&] { const auto it = m_last.find(what); return it == m_last.end() ? nlohmann::json() : it->second; }); }

    AccountPrinter printer(const std::string& serial) const { return locked([&] { return m_printers.at(serial); }); }
    void change(const std::string& serial, const std::function<void(AccountPrinter&)>& f) { locked([&] { f(m_printers[serial]); return 0; }); }

    // The service lets the connections of now and later reach this printer; a printer that is not let in stays silent.
    void let_in(const std::string& serial) { locked([&] { m_let_in.insert(serial); return 0; }); }
    // The connection ends when this method arrives, before anything is confirmed.
    void break_on(const std::string& method) { locked([&] { m_break_on = method; return 0; }); }
    void refuse_sign_in(bool on) { m_refuse = on; }
    void refuse_listening(bool on) { m_deaf = on; }
    void no_confirmations(bool on) { m_no_confirmations = on; }
    // After a method was answered, on the broker's thread.
    std::function<void(const std::string& serial, const std::string& method)> after;

    void hang_up()
    {
        std::lock_guard<std::mutex> l(m_sockets_mutex);
        boost::system::error_code   ec;
        for (auto* s : m_sockets) {
            s->shutdown(boost::asio::ip::tcp::socket::shutdown_both, ec);
        }
    }

private:
    using Stream = boost::asio::ssl::stream<boost::asio::ip::tcp::socket>;

    void accept()
    {
        for (;;) {
            boost::asio::ip::tcp::socket socket { m_io };
            boost::system::error_code    ec;
            m_acceptor.accept(socket, ec);
            if (ec || m_stopping)
                return;
            auto stream = std::make_shared<Stream>(std::move(socket), m_tls);
            m_serving.emplace_back([this, stream] {
                {
                    std::lock_guard<std::mutex> l(m_sockets_mutex);
                    m_sockets.push_back(&stream->next_layer());
                }
                try {
                    serve(*stream);
                } catch (const std::exception&) {}
                std::lock_guard<std::mutex> l(m_sockets_mutex);
                m_sockets.remove(&stream->next_layer());
                boost::system::error_code ignored;
                stream->next_layer().close(ignored);
            });
        }
    }

    void serve(Stream& stream)
    {
        namespace W = Slic3r::MqttWire;
        stream.handshake(boost::asio::ssl::stream_base::server);
        const auto send = [&stream](const std::string& bytes) { boost::asio::write(stream, boost::asio::buffer(bytes)); };
        struct Open
        {
            std::atomic<int>& n;
            bool              counted { false };
            ~Open() { if (counted) --n; }
        } open { m_open };
        std::set<std::string>    heard;
        std::vector<std::string> held; // late answers
        uint16_t                 packet = 0;
        std::string              in;
        char                     piece[4096];
        const auto               tell = [&](const std::string& topic, const nlohmann::json& body) {
            if (heard.count(topic))
                send(W::publish(++packet, topic, body.dump()));
        };
        for (;;) {
            in.append(piece, stream.read_some(boost::asio::buffer(piece)));
            W::Frame f;
            while (W::cut(in.data(), in.size(), f) == W::Cut::Packet) {
                const std::string body = in.substr(f.body, f.length);
                in.erase(0, f.whole());
                switch (f.first >> 4) {
                case 1:
                    send(std::string("\x20\x02\x00", 3) + char(m_refuse ? 5 : 0));
                    if (m_refuse)
                        return;
                    ++m_connections;
                    ++m_open;
                    open.counted = true;
                    break;
                case 8: {
                    const bool no = m_deaf;
                    if (!no)
                        heard.insert(body.substr(4, body.size() - 5));
                    send(std::string("\x90\x03", 2) + body.substr(0, 2) + char(no ? 0x80 : 1));
                    break;
                }
                case 12: send(std::string("\xd0\x00", 2)); break;
                case 14: ++m_goodbyes; return;
                case 3: {
                    W::Packet p;
                    if (!W::read(f.first, body.data(), body.size(), p))
                        return;
                    if (!command(p, send, tell, held))
                        return;
                    break;
                }
                default: break;
                }
            }
        }
    }

    // False: the connection ends here.
    template<class Send, class Tell> bool command(const Slic3r::MqttWire::Packet& p, const Send& send, const Tell& tell, std::vector<std::string>& held)
    {
        using nlohmann::json;
        const std::string serial = p.topic.substr(0, p.topic.find('/'));
        const json        ask    = json::parse(p.payload);
        const std::string method = ask.at("method").get<std::string>();
        json              answer = { { "id", ask.at("id") }, { "jsonrpc", "2.0" } };
        bool              speaks = true, late = false, news = false;
        std::string       file;
        {
            std::lock_guard<std::mutex> l(m_mutex);
            m_asked.push_back(serial + " " + method);
            m_last[serial + " " + method] = ask.value("params", json());
            if (method == m_break_on) {
                m_break_on.clear();
                return false;
            }
            const auto it = m_printers.find(serial);
            speaks        = it != m_printers.end() && m_let_in.count(serial) != 0 && it->second.silent.count(method) == 0;
            if (speaks) {
                AccountPrinter& printer = it->second;
                late                    = printer.late.count(method) != 0;
                if (printer.refuses.count(method))
                    answer["error"] = { { "code", 400 }, { "message", "refused" } };
                else if (printer.unknown.count(method))
                    answer["error"] = { { "code", -32601 }, { "message", "Method not found" } };
                else if (method == "machine.system_info")
                    answer["result"] = { { "system_info", { { "product_info", { { "machine_type", "Snapmaker U1" },
                                                                                { "serial_number", printer.calls_itself.empty() ? serial : printer.calls_itself } } } } } };
                else if (method == "printer.objects.list")
                    answer["result"] = { { "objects", { "gcode", "extruder", "extruder1", "extruder2", "extruder3", "heater_bed", "fan", "led cavity_led",
                                                        "print_task_config", "toolhead", "print_stats" } } };
                else if (method == "printer.objects.query")
                    answer["result"] = { { "status", status(printer) } };
                else if (method == "server.files.metadata")
                    answer["result"] = { { "size", printer.size } };
                else {
                    answer["result"] = "ok";
                    news             = method == "server.files.pull";
                }
            }
            // A start counts whether or not it is answered.
            if (it != m_printers.end() && m_let_in.count(serial) != 0 && method == "printer.print.start" && it->second.prints) {
                it->second.state = "printing";
                it->second.file  = ask["params"].value("filename", "");
            }
        }
        if (!m_no_confirmations)
            send(Slic3r::MqttWire::acknowledge(p.id));
        if (speaks && late)
            held.push_back(answer.dump());
        else if (speaks) {
            for (const std::string& h : held)
                tell(serial + "/response", json::parse(h));
            held.clear();
            tell(serial + "/response", answer);
        }
        if (news)
            for (const json& step : { json{ { "state", "downloading" }, { "percent", 50 } }, json{ { "state", "ready" }, { "path", "gcodes/part.gcode" } } })
                tell(serial + "/notification", { { "jsonrpc", "2.0" }, { "method", "notify_file_pull_progress" }, { "params", json::array({ step }) } });
        if (after)
            after(serial, method);
        return true;
    }

    static nlohmann::json status(const AccountPrinter& p)
    {
        using nlohmann::json;
        json s;
        s["print_stats"]       = { { "state", p.state }, { "filename", p.file }, { "message", "" } };
        s["print_task_config"] = { { "filament_type", { "PLA", "PLA", "PETG", "PLA" } },
                                   { "filament_color_rgba", { "FF0000FF", "00FF00FF", "0000FFFF", "FFFFFFFF" } },
                                   { "filament_exist", { true, true, true, false } } };
        for (int i = 0; i < 4; ++i)
            s[i == 0 ? "extruder" : "extruder" + std::to_string(i)] = { { "temperature", 25.0 }, { "target", 0.0 }, { "nozzle_diameter", 0.4 } };
        return s;
    }

    boost::asio::io_context                     m_io;
    boost::asio::ssl::context                   m_tls { boost::asio::ssl::context::tls_server };
    boost::asio::ip::tcp::acceptor              m_acceptor { m_io };
    unsigned short                              m_port { 0 };
    std::atomic<bool>                           m_stopping { false }, m_refuse { false }, m_deaf { false }, m_no_confirmations { false };
    std::atomic<int>                            m_connections { 0 }, m_open { 0 }, m_goodbyes { 0 };
    mutable std::mutex                          m_mutex;
    std::map<std::string, AccountPrinter>       m_printers;
    std::set<std::string>                       m_let_in;
    std::string                                 m_break_on;
    std::vector<std::string>                    m_asked;
    std::map<std::string, nlohmann::json>       m_last;
    std::mutex                                  m_sockets_mutex;
    std::list<boost::asio::ip::tcp::socket*>    m_sockets;
    std::list<std::thread>                      m_serving;
    std::thread                                 m_thread;
};

// The service, and the account of someone signed in to it. Its printers: FAKE0001 "Garage" and FAKE0002 "Attic".
struct FakeAccount
{
    static constexpr const char* TOKEN = "secret-token-4711";

    TestCa                   ca;
    TestCa::Issued           client { ca.issue(nullptr) };
    std::unique_ptr<FakeBroker> broker;
    nlohmann::json           rows = nlohmann::json::array({ row("FAKE0001", 101, "Garage", true), row("FAKE0002", 102, "Attic", true) });
    std::string              host { "127.0.0.1" }, handed_out_ca;
    Slic3r::GUI::SnapmakerAccount::Times times;

    mutable std::mutex       mutex; // what follows
    std::vector<std::string> requests;     // "POST list", "GET getMqttCert", "GET checkAuth FAKE0001", "PUT", ...
    std::vector<std::string> bodies;
    std::map<std::string, Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer> instead; // by what it is asked: this answer
    std::function<void(const std::string&)> during; // called with what was asked, before it is answered

    explicit FakeAccount(const char* names = "DNS:localhost,IP:127.0.0.1", const TestCa* clients = nullptr)
    {
        broker = std::make_unique<FakeBroker>(ca.issue(names), (clients != nullptr ? *clients : ca).pem());
        times.connect_ms = 5000;
        times.first_ms   = 400;
        times.again_ms   = 40;
        for (const char* serial : { "FAKE0001", "FAKE0002" })
            broker->change(serial, [](AccountPrinter&) {});
    }

    static nlohmann::json row(const std::string& serial, int id, const std::string& name, bool online)
    {
        return { { "deviceId", id }, { "sn", serial }, { "name", name }, { "productName", "Snapmaker U1" }, { "online", online } };
    }
    static Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer good(const nlohmann::json& data)
    {
        Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer a;
        a.status = 201; // as the service answers a POST
        a.body   = nlohmann::json{ { "code", 200 }, { "msg", "ok" }, { "data", data } }.dump();
        return a;
    }
    static Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer bad(long long code, const std::string& msg)
    {
        Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer a;
        a.status = 200;
        a.body   = nlohmann::json{ { "code", code }, { "msg", msg } }.dump();
        return a;
    }

    Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer answer(const std::string& method, const std::string& url, const std::string& body)
    {
        using nlohmann::json;
        std::string what = method;
        if (method != "PUT") {
            const size_t at = url.find("/user/device/");
            what += " " + url.substr(at + 13, url.find('?') == std::string::npos ? std::string::npos : url.find('?') - at - 13);
            if (const size_t sn = url.find("&sn="); sn != std::string::npos)
                what += " " + url.substr(sn + 4);
        }
        std::function<void(const std::string&)> tell;
        {
            std::lock_guard<std::mutex> l(mutex);
            requests.push_back(what);
            bodies.push_back(body);
            tell = during;
        }
        if (tell)
            tell(what);
        std::lock_guard<std::mutex> l(mutex);
        if (const auto it = instead.find(what); it != instead.end())
            return it->second;
        if (what == "POST list")
            return good(rows);
        if (what == "GET getMqttCert")
            return good({ { "endpoint", host }, { "port", broker->port() }, { "clientId", "cert-0815" }, { "cert", client.cert }, { "key", client.key },
                          { "ca", handed_out_ca }, { "topics", { { "publish", { "/request" } }, { "subscribe", { "/response", "/notification" } } } } });
        if (what.compare(0, 14, "GET checkAuth ") == 0) {
            broker->let_in(what.substr(14));
            return good(true);
        }
        if (what == "POST upload/create")
            return good({ { "url", "https://files.example/put" } });
        if (what == "POST upload/completed")
            return good({ { "url", "https://files.example/get" } });
        Slic3r::GUI::SnapmakerCloudRoute::HttpAnswer a;
        a.status = method == "PUT" ? 200 : 404;
        return a;
    }

    int count(const std::string& what) const
    {
        std::lock_guard<std::mutex> l(mutex);
        return int(std::count(requests.begin(), requests.end(), what));
    }
    size_t asked() const
    {
        std::lock_guard<std::mutex> l(mutex);
        return requests.size();
    }

    // Signed in; this object has to outlive it. Its roots are the test's own, unless `trusted` is false.
    std::shared_ptr<Slic3r::GUI::SnapmakerAccount::Account> sign_in(bool trusted = true)
    {
        namespace SA = Slic3r::GUI::SnapmakerAccount;
        SA::Options options;
        options.times = times;
        if (trusted)
            options.test_roots = ca.pem();
        auto account = std::make_shared<SA::Account>(
            SA::Service("https://service.example/api", TOKEN,
                        [this](const std::string& method, const std::string& url, const std::map<std::string, std::string>&, const std::string& body) {
                            return answer(method, url, body);
                        }),
            options);
        account->set_upload([this](const std::string& method, const std::string& url, const std::map<std::string, std::string>&, const std::string& body,
                                   const std::function<bool()>&) { return answer(method, url, body); });
        return account;
    }
};

inline bool wait_for(const std::function<bool()>& that, int ms = 5000)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!that()) {
        if (std::chrono::steady_clock::now() > until)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}
