// The printers of the signed-in Snapmaker account (SnapmakerAccount): what the service says and how it is read, and the
// one connection to the broker all of them share, against a service and a broker in this process
// (fake_snapmaker_account.hpp, 127.0.0.1). Nothing here reaches Snapmaker.

#include <catch2/catch.hpp>

#include "fake_snapmaker_account.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/Utils/MqttTls.hpp"
#include "slic3r/Utils/SystemRoots.hpp"

#include <boost/log/core.hpp>
#include <boost/log/sinks/sync_frontend.hpp>
#include <boost/log/sinks/text_ostream_backend.hpp>
#include <boost/make_shared.hpp>

#include <random>
#include <sstream>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace SA    = Slic3r::GUI::SnapmakerAccount;
namespace Route = Slic3r::GUI::SnapmakerCloudRoute;
using nlohmann::json;
using Route::Sent;

namespace {

Sent query(Route::Session& s, json& reply, int within = 3000)
{
    return s.request(s.serial(), "printer.objects.query", { { "objects", { { "print_stats", nullptr } } } }, within, reply);
}

Route::HttpAnswer http(unsigned status, const std::string& body)
{
    Route::HttpAnswer a;
    a.status = status;
    a.body   = body;
    return a;
}

// Everything logged while it lives.
class Logged
{
    using Sink = boost::log::sinks::synchronous_sink<boost::log::sinks::text_ostream_backend>;

public:
    Logged()
    {
        m_sink = boost::make_shared<Sink>();
        m_sink->locked_backend()->add_stream(boost::shared_ptr<std::ostream>(&m_text, [](std::ostream*) {}));
        m_sink->locked_backend()->auto_flush(true);
        boost::log::core::get()->add_sink(m_sink);
        boost::log::core::get()->reset_filter();
        m_enabled = boost::log::core::get()->get_logging_enabled();
        boost::log::core::get()->set_logging_enabled(true);
    }
    ~Logged()
    {
        boost::log::core::get()->remove_sink(m_sink);
        boost::log::core::get()->set_logging_enabled(m_enabled);
    }
    std::string text()
    {
        const auto backend = m_sink->locked_backend(); // nobody writes meanwhile
        return m_text.str();
    }

private:
    std::ostringstream       m_text;
    boost::shared_ptr<Sink>  m_sink;
    bool                     m_enabled { true };
};

} // namespace

TEST_CASE("Snapmaker account: the list of printers", "[SnapmakerAccount]")
{
    const json rows = json::parse(R"([
        {"deviceId": 7, "sn": "FAKE0001", "name": " Garage\n", "productName": "Snapmaker U1", "online": true},
        {"deviceId": "8", "sn": "FAKE0002", "dev_name": "Attic", "model_name": "U1", "online": 1},
        {"deviceId": 9, "sn": "FAKE0003", "productName": "Snapmaker J1", "online": true},
        {"deviceId": 10, "sn": "FAKE0004"},
        {"deviceId": 11, "sn": "FAKE/0005", "productName": "U1"},
        {"deviceId": 12, "sn": "FAKE+", "productName": "U1"},
        {"deviceId": 13, "sn": "", "productName": "U1"},
        {"sn": "FAKE0006", "productName": "U1"},
        {"deviceId": 14, "sn": "fake0001", "productName": "U1"},
        5, null, "x", []
    ])");
    const auto printers = SA::read_printers(rows);
    REQUIRE(printers.size() == 3);
    CHECK(printers[0].id == "7");
    CHECK(printers[0].name == "Garage");
    CHECK(printers[0].online);
    CHECK(printers[1].id == "8");
    CHECK(printers[1].name == "Attic");
    CHECK(printers[1].online);
    CHECK(printers[2].serial == "FAKE0004"); // the service does not say what it is: shown
    CHECK_FALSE(printers[2].online);
    CHECK(SA::read_printers(json::object()).empty());
    CHECK(SA::read_printers(nullptr).empty());
}

TEST_CASE("Snapmaker account: what the broker is signed in to with", "[SnapmakerAccount]")
{
    json     data = { { "endpoint", "broker.example" }, { "clientId", "c1" }, { "cert", "C" }, { "key", "K" } };
    SA::Pass pass;
    REQUIRE(SA::read_pass(data, pass));
    CHECK(pass.port == 8883);
    CHECK(pass.request == "/request");
    CHECK(pass.response == "/response");
    CHECK(pass.notification == "/notification");

    SECTION("the other names of the fields")
    {
        REQUIRE(SA::read_pass({ { "ip", "b.example" }, { "port", "443" }, { "clientid", "c2" }, { "secretId", "C2" }, { "secretKey", "K2" }, { "trustCert", "R" },
                                { "subscribeTopics", { "/response/v2" } }, { "publishTopics", { "/request/v2" } } },
                              pass));
        CHECK(pass.host == "b.example");
        CHECK(pass.port == 443);
        CHECK(pass.client_id == "c2");
        CHECK(pass.cert.text() == "C2");
        CHECK(pass.key.text() == "K2");
        CHECK(pass.ca == "R");
        CHECK(pass.request == "/request/v2");
        CHECK(pass.response == "/response/v2");
        CHECK(pass.notification == "/notification");
    }
    SECTION("a topic with a wildcard is not taken")
    {
        data["topics"] = { { "publish", { "/request/#", "/request/+" } }, { "subscribe", { "/response/#" } } };
        REQUIRE(SA::read_pass(data, pass));
        CHECK(pass.request == "/request");
        CHECK(pass.response == "/response");
    }
    SECTION("nothing missing, and a port that is one")
    {
        for (const char* k : { "endpoint", "clientId", "cert", "key" }) {
            json less = data;
            less.erase(k);
            CHECK_FALSE(SA::read_pass(less, pass));
            less[k] = 5;
            CHECK_FALSE(SA::read_pass(less, pass));
        }
        for (const json& port : { json(0), json(65536), json(-1), json("x"), json(1.5), json(true), json("99999999999999999999") }) {
            data["port"] = port;
            CHECK_FALSE(SA::read_pass(data, pass));
        }
    }
    CHECK_FALSE(SA::read_pass(nullptr, pass));
}

TEST_CASE("Snapmaker account: the service's answers", "[SnapmakerAccount]")
{
    const std::string token = "tok-123";
    json              data;
    const auto        kind = [&](unsigned status, const std::string& body) { return SA::read_answer(http(status, body), token, data).kind; };
    CHECK(kind(200, R"({"code":200,"data":[1]})") == SA::Trouble::None);
    CHECK(data == json::array({ 1 }));
    CHECK(kind(200, R"({"code":0})") == SA::Trouble::None);
    CHECK(kind(0, "") == SA::Trouble::Unreachable);
    CHECK(kind(401, "") == SA::Trouble::Ended);
    CHECK(kind(403, "<html>") == SA::Trouble::Ended);
    CHECK(kind(200, R"({"code":401})") == SA::Trouble::Ended);
    CHECK(kind(200, R"({"code":100002,"msg":"x"})") == SA::Trouble::Ended);
    CHECK(kind(200, R"({"code":601005})") == SA::Trouble::Certificate);
    CHECK(kind(200, R"({"code":602007,"msg":"not authorised"})") == SA::Trouble::Said);
    CHECK(kind(200, "not json") == SA::Trouble::Said);
    CHECK(kind(200, "[]") == SA::Trouble::Said);
    CHECK(kind(500, R"({"data":1})") == SA::Trouble::Said);
    CHECK(data.is_null());

    // The token is cut out of what the service says, and so is the rest of a long text.
    const SA::Trouble t = SA::read_answer(http(200, json{ { "code", 9 }, { "msg", "bad token tok-123\n" + std::string(500, 'x') } }.dump()), token, data);
    CHECK(SA::words(t).find(token) == std::string::npos);
    CHECK(SA::words(t).find("bad token ***") != std::string::npos);
    CHECK(SA::words(t).size() < 300);
}

TEST_CASE("Snapmaker account: hostile answers are read without harm", "[SnapmakerAccount]")
{
    std::mt19937      random(1846);
    const std::string good = R"({"code":200,"msg":"ok","data":[{"deviceId":7,"sn":"FAKE0001","name":"Garage","productName":"U1","online":true}],)"
                             R"("endpoint":"b","port":"8883","clientId":"c","cert":"C","key":"K","topics":{"publish":["/request"],"subscribe":["/response",3]}})";
    const json        odd  = json::array({ nullptr, true, -1, 1e300, 18446744073709551615ULL, "", std::string(5000, '/'), json::array(), json::object() });
    int               read = 0;
    for (int round = 0; round < 5000; ++round) {
        std::string s = good;
        for (int i = 0; i < int(random() % 4); ++i)
            s[random() % s.size()] = char(random());
        json data;
        SA::read_answer(http(round % 3 ? 200 : random() % 600, s), "t", data);
        read += int(SA::read_printers(data).size());
        // Every field as something else.
        json j = json::parse(good);
        for (auto& item : j["data"][0].items())
            if (random() % 3 == 0)
                item.value() = odd[random() % odd.size()];
        for (const char* k : { "endpoint", "port", "clientId", "cert", "key", "topics" })
            if (random() % 4 == 0)
                j[k] = odd[random() % odd.size()];
        read += int(SA::read_printers(j["data"]).size());
        SA::Pass pass;
        if (SA::read_pass(j, pass) && (pass.host.empty() || pass.port == 0))
            FAIL_CHECK("a way to the broker without a broker");
    }
    CHECK(read > 0);
    json data;
    SA::read_answer(http(200, std::string(3000000, '[')), "t", data); // deep nesting, or too large: either way no crash
    CHECK(data.is_null());
}

TEST_CASE("Snapmaker account: nothing is asked before somebody asks", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    CHECK(account->list().printers.empty());
    CHECK(account->session_for("FAKE0001") == nullptr); // not known yet
    CHECK(fake.asked() == 0);

    const auto list = account->refresh();
    CHECK(list.asked);
    CHECK_FALSE(list.trouble);
    REQUIRE(list.printers.size() == 2);
    CHECK(fake.asked() == 1);
    // A session asks nothing by being there, either.
    const auto session = account->session_for("fake0001"); // as an address' own serial may be spelled
    REQUIRE(session);
    CHECK(session->serial() == "FAKE0001");
    CHECK(fake.asked() == 1);
    CHECK(fake.broker->connections() == 0);
}

TEST_CASE("Snapmaker account: two printers over one connection, each let in first", "[SnapmakerAccount]")
{
    FakeAccount fake;
    fake.broker->change("FAKE0002", [](AccountPrinter& p) { p.state = "printing"; p.file = "other.gcode"; });
    const auto account = fake.sign_in();
    account->refresh();
    const auto one = account->session_for("FAKE0001"), two = account->session_for("FAKE0002");
    json       a, b;
    REQUIRE(query(*one, a) == Sent::Answered);
    REQUIRE(query(*two, b) == Sent::Answered);
    CHECK(a["data"]["status"]["print_stats"]["state"] == "standby");
    CHECK(b["data"]["status"]["print_stats"]["state"] == "printing");
    REQUIRE(query(*one, a) == Sent::Answered);
    CHECK(a["data"]["status"]["print_stats"]["state"] == "standby");
    CHECK(fake.broker->connections() == 1);
    CHECK(fake.count("GET getMqttCert") == 1);
    CHECK(fake.count("GET checkAuth FAKE0001") == 1); // once per connection
    CHECK(fake.count("GET checkAuth FAKE0002") == 1);

    // At the same time.
    std::atomic<int> answered { 0 }, mixed { 0 };
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; ++i)
        threads.emplace_back([&, i] {
            const auto  s = account->session_for(i % 2 ? "FAKE0002" : "FAKE0001");
            for (int n = 0; n < 10; ++n) {
                json r;
                if (query(*s, r) != Sent::Answered)
                    continue;
                ++answered;
                if (r["data"]["status"]["print_stats"]["state"] != (i % 2 ? "printing" : "standby"))
                    ++mixed;
            }
        });
    for (auto& t : threads)
        t.join();
    CHECK(answered == 40);
    CHECK(mixed == 0);
    CHECK(fake.broker->connections() == 1);
}

TEST_CASE("Snapmaker account: a broker that is not the one it should be is refused", "[SnapmakerAccount][MqttTls]")
{
    json        reply;
    std::string says;
    const char* names   = "DNS:localhost,IP:127.0.0.1";
    bool        trusted = true;
    SECTION("its certificate is for another server") { names = "DNS:other.example"; says = "belongs to another server"; }
    SECTION("its certificate is for another address") { names = "IP:127.0.0.2"; says = "belongs to another server"; }
    SECTION("nobody knows who signed its certificate") { trusted = false; says = "is not trusted"; }
    FakeAccount fake(names);
    const auto  account = fake.sign_in(trusted);
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    CHECK(query(*session, reply) == Sent::Refused);
    CAPTURE(session->why());
    CHECK(session->why().find(says) != std::string::npos);
    CHECK(session->why().find("127.0.0.1") == std::string::npos);
    CHECK(fake.broker->connections() == 0);
    CHECK(fake.broker->asked().empty());
}

TEST_CASE("Snapmaker account: a root the service names counts for its broker", "[SnapmakerAccount][MqttTls]")
{
    FakeAccount fake;
    json        reply;
    TestCa      other;
    bool        good = false;
    SECTION("the right one, and the broker by its name") { fake.handed_out_ca = fake.ca.pem(); fake.host = "localhost"; good = true; }
    SECTION("another one") { fake.handed_out_ca = other.pem(); }
    SECTION("something else") { fake.handed_out_ca = "-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n"; }
    const auto account = fake.sign_in(false);
    account->refresh();
    CHECK((query(*account->session_for("FAKE0001"), reply) == Sent::Answered) == good);
}

TEST_CASE("Snapmaker account: hosts that are not connected to", "[SnapmakerAccount][MqttTls][AgentTestMode]")
{
    TestCa          ca;
    const auto      own = ca.issue(nullptr);
    MqttTls::Config config;
    config.client_id  = "c";
    config.cert_pem   = own.cert;
    config.key_pem    = own.key;
    config.connect_ms = 2000;
    for (const char* host : { "", "-x", ".x", "a b", "user@host", "host/path", "host:1", "192.0.2.1", "broker.example" }) {
        const AgentTestMode::ScopedForTests on; // the last two are good names, but not for a hidden copy
        MqttTls::Fault                      fault = MqttTls::Fault::None;
        config.host                               = host;
        INFO(host);
        CHECK(MqttTls::open(config, {}, {}, {}, fault) == nullptr);
        CHECK(int(fault) == int(MqttTls::Fault::Address));
    }
}

#ifdef _WIN32
TEST_CASE("Snapmaker account: Windows' own roots can be read", "[SnapmakerAccount][MqttTls]")
{
    const std::vector<std::string> roots = windows_root_certificates();
    CHECK(roots.size() > 5);
    for (const std::string& der : roots) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(der.data());
        X509*                x = d2i_X509(nullptr, &p, long(der.size()));
        CHECK(x != nullptr);
        X509_free(x);
    }
}
#endif

TEST_CASE("Snapmaker account: a broker that does not let us in", "[SnapmakerAccount][MqttTls]")
{
    json        reply;
    std::string says;
    TestCa      others;
    const auto  tries = [&](FakeAccount& fake) {
        const auto account = fake.sign_in();
        account->refresh();
        const auto session = account->session_for("FAKE0001");
        CHECK(query(*session, reply) == Sent::Refused);
        CAPTURE(session->why());
        CHECK(session->why().find(says) != std::string::npos);
        CHECK(fake.broker->asked().empty());
    };
    SECTION("our certificate is not one of its own")
    {
        says = "did not accept the account's certificate";
        FakeAccount fake("IP:127.0.0.1", &others);
        tries(fake);
    }
    SECTION("the sign-in is refused")
    {
        says = "did not let the account in";
        FakeAccount fake;
        fake.broker->refuse_sign_in(true);
        tries(fake);
    }
    SECTION("the printer may not be listened to")
    {
        says = "does not let this account hear the printer";
        FakeAccount fake;
        fake.broker->refuse_listening(true);
        tries(fake);
    }
    SECTION("the service's certificate cannot be read")
    {
        says = "could not be read";
        FakeAccount fake;
        fake.client.key = "nonsense";
        tries(fake);
    }
    SECTION("the service does not open the way to this printer")
    {
        says = "not yours";
        FakeAccount fake;
        fake.instead["GET checkAuth FAKE0001"] = FakeAccount::bad(602007, "not yours");
        tries(fake);
        CHECK(fake.broker->connections() == 0);
    }
}

TEST_CASE("Snapmaker account: a command is asked once, and a late answer is nobody's", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    REQUIRE(query(*session, reply) == Sent::Answered);
    fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.late = { "printer.gcode.script" }; });
    CHECK(session->request("FAKE0001", "printer.gcode.script", { { "script", "M117" } }, 200, reply) == Sent::NoAnswer);
    CHECK_FALSE(session->why().empty());
    // The late answer comes together with this one's.
    REQUIRE(query(*session, reply) == Sent::Answered);
    CHECK(reply["data"]["status"]["print_stats"]["state"] == "standby");
    CHECK(fake.broker->count("FAKE0001 printer.gcode.script") == 1);
}

TEST_CASE("Snapmaker account: the connection breaks between the question and its answer", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    REQUIRE(query(*session, reply) == Sent::Answered);
    fake.broker->break_on("printer.print.start");
    CHECK(session->request("FAKE0001", "printer.print.start", { { "filename", "a.gcode" } }, 3000, reply) == Sent::NoAnswer);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(fake.broker->count("FAKE0001 printer.print.start") == 1); // never a second time
    // The next question makes another connection, and the service opens the way again.
    REQUIRE(query(*session, reply) == Sent::Answered);
    CHECK(fake.broker->connections() == 2);
    CHECK(fake.count("GET checkAuth FAKE0001") == 2);
    CHECK(fake.broker->count("FAKE0001 printer.print.start") == 1);
}

TEST_CASE("Snapmaker account: a command the broker did not confirm is not left behind", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    REQUIRE(query(*session, reply) == Sent::Answered);
    fake.broker->no_confirmations(true);
    fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { "printer.gcode.script" }; });
    CHECK(session->request("FAKE0001", "printer.gcode.script", {}, 200, reply) == Sent::NoAnswer);
    CHECK(wait_for([&] { return !fake.broker->connected(); })); // cut: nothing of it can arrive any more
    // An answer is as good as a confirmation.
    REQUIRE(query(*session, reply) == Sent::Answered);
    CHECK(account->connected());
}

TEST_CASE("Snapmaker account: a printer that is off does not take the others with it", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    const auto one = account->session_for("FAKE0001"), two = account->session_for("FAKE0002");
    json       reply;
    REQUIRE(query(*one, reply) == Sent::Answered);
    fake.broker->change("FAKE0002", [](AccountPrinter& p) { p.silent = { "printer.objects.query" }; });
    const auto began = std::chrono::steady_clock::now();
    CHECK(query(*two, reply, 10000) == Sent::NoAnswer); // not waited for as long as for a printer that has answered before
    CHECK(std::chrono::steady_clock::now() - began < std::chrono::seconds(5));
    REQUIRE(query(*one, reply) == Sent::Answered);
    CHECK(fake.broker->connections() == 1);
}

TEST_CASE("Snapmaker account: after failures it waits before it tries again", "[SnapmakerAccount]")
{
    FakeAccount fake;
    fake.times.again_ms = 60000;
    fake.broker->refuse_sign_in(true);
    const auto account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    for (int i = 0; i < 20; ++i)
        CHECK(query(*session, reply) == Sent::Refused);
    CHECK(fake.count("GET getMqttCert") <= 3);
    CHECK(session->why().find("did not let the account in") != std::string::npos); // still said why
}

TEST_CASE("Snapmaker account: the connection ends when nobody asks any more", "[SnapmakerAccount]")
{
    FakeAccount fake;
    fake.times.unused_ms  = 100;
    fake.times.silence_ms = 1200; // looked at six times as often
    const auto account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    REQUIRE(query(*session, reply) == Sent::Answered);
    CHECK(wait_for([&] { return !account->connected(); }));
    CHECK(wait_for([&] { return fake.broker->goodbyes() == 1; }));
    REQUIRE(query(*session, reply) == Sent::Answered); // and comes back by itself when it is wanted, at once
    CHECK(fake.broker->connections() == 2);
    CHECK(fake.count("GET getMqttCert") == 1);

    // Somebody who waits for the printer's news keeps it.
    session->watch_pull([](const std::string&, const json&) {});
    REQUIRE(session->keep_watch());
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(account->connected());
    CHECK(fake.broker->connections() <= 3);
    session->watch_pull({});
    CHECK(wait_for([&] { return !account->connected(); }));
}

TEST_CASE("Snapmaker account: signing out ends everything", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    const auto session = account->session_for("FAKE0001");
    json       reply;
    REQUIRE(query(*session, reply) == Sent::Answered);
    SECTION("the person signs out") { account->end(); }
    SECTION("the service does not know the sign-in any more")
    {
        fake.instead["POST list"] = FakeAccount::bad(401, "expired " + std::string(FakeAccount::TOKEN));
        const auto list = account->refresh();
        CHECK(list.printers.empty());
        CHECK(list.trouble.kind == SA::Trouble::Ended);
        CHECK(SA::words(list.trouble).find("log in again") != std::string::npos);
    }
    CHECK(account->ended());
    CHECK(wait_for([&] { return !fake.broker->connected(); }));
    const size_t asked = fake.asked();
    CHECK(session->serial().empty());
    CHECK(session->request("FAKE0001", "printer.objects.query", {}, 1000, reply) == Sent::Refused);
    CHECK_FALSE(session->keep_watch());
    CHECK(account->storage() == nullptr);
    account->refresh();
    CHECK(fake.asked() == asked);
    CHECK(fake.broker->connections() == 1);
}

TEST_CASE("Snapmaker account: a certificate that is over is asked for once more", "[SnapmakerAccount]")
{
    FakeAccount fake;
    const auto  account = fake.sign_in();
    account->refresh();
    json reply;
    REQUIRE(query(*account->session_for("FAKE0001"), reply) == Sent::Answered);
    fake.instead["GET checkAuth FAKE0002"] = FakeAccount::bad(601005, "over");
    fake.during = [&fake](const std::string& what) {
        if (what == "GET getMqttCert") { // the second certificate is good
            std::lock_guard<std::mutex> l(fake.mutex);
            fake.instead.clear();
        }
    };
    REQUIRE(query(*account->session_for("FAKE0002"), reply) == Sent::Answered);
    CHECK(fake.count("GET getMqttCert") == 2);
    CHECK(fake.count("GET checkAuth FAKE0002") == 2);
    CHECK(fake.broker->connections() == 2);
}

TEST_CASE("Snapmaker account: the log says at which step a connection was not made", "[SnapmakerAccount]")
{
    const auto logged = [](FakeAccount& fake, bool trusted = true) {
        Logged     log;
        const auto account = fake.sign_in(trusted);
        account->refresh();
        json reply;
        query(*account->session_for("FAKE0001"), reply);
        return log.text();
    };
    std::string text;
    SECTION("nobody listens")
    {
        FakeAccount fake;
        {
            const unsigned short port = fake.broker->port();
            fake.broker.reset();
            fake.instead["GET getMqttCert"] = FakeAccount::good({ { "endpoint", fake.host }, { "port", port }, { "clientId", "cert-0815" }, { "cert", fake.client.cert },
                { "key", fake.client.key }, { "topics", { { "publish", { "/request" } }, { "subscribe", { "/response", "/notification" } } } } });
            fake.instead["GET checkAuth FAKE0001"] = FakeAccount::good(true);
        }
        text = logged(fake);
        CHECK(text.find("step 2 of 4 (connecting) failed: error ") != std::string::npos);
    }
    SECTION("a certificate nobody trusts")
    {
        FakeAccount fake;
        text = logged(fake, false);
        CHECK(text.find("step 3 of 4 (TLS handshake) failed: error ") != std::string::npos);
    }
    SECTION("the broker does not let it in")
    {
        FakeAccount fake;
        fake.broker->refuse_sign_in(true);
        text = logged(fake);
        CHECK(text.find("step 4 of 4 (signing in) failed: the broker's answer 5") != std::string::npos);
    }
    SECTION("a certificate that cannot be read")
    {
        FakeAccount fake;
        fake.client.cert = "nothing";
        text = logged(fake);
        CHECK(text.find("(preparing) failed: the certificate or its key") != std::string::npos);
    }
    SECTION("the printer's answers cannot be listened to")
    {
        FakeAccount fake;
        fake.broker->refuse_listening(true);
        text = logged(fake);
        CHECK(text.find("printer #1: its answers cannot be listened to (the broker says no)") != std::string::npos);
    }
    CAPTURE(text);
    for (const char* secret : { "FAKE000", FakeAccount::TOKEN, "Garage", "127.0.0.1", "cert-0815", "service.example", "BEGIN" })
        CHECK(text.find(secret) == std::string::npos);
}

TEST_CASE("Snapmaker account: the log names no printer and no secret", "[SnapmakerAccount]")
{
    Logged            log;
    FakeAccount       fake;
    const std::string cert = fake.client.cert.substr(40, 40), key = fake.client.key.substr(40, 40);
    {
        const auto account = fake.sign_in();
        account->refresh();
        json reply;
        REQUIRE(query(*account->session_for("FAKE0001"), reply) == Sent::Answered);
        fake.broker->change("FAKE0002", [](AccountPrinter& p) { p.silent = { "printer.objects.query" }; });
        query(*account->session_for("FAKE0002"), reply);
        fake.broker->break_on("printer.objects.query");
        query(*account->session_for("FAKE0001"), reply);
        fake.instead["POST list"] = FakeAccount::bad(602000, std::string("no FAKE0001 for ") + FakeAccount::TOKEN);
        const auto list = account->refresh();
        CHECK(SA::words(list.trouble).find(FakeAccount::TOKEN) == std::string::npos);
    }
    const std::string text = log.text();
    CAPTURE(text);
    CHECK(text.find("printer #1") != std::string::npos);
    for (const std::string& secret : { std::string("FAKE000"), std::string(FakeAccount::TOKEN), std::string("Garage"), std::string("Attic"), std::string("127.0.0.1"),
                                       std::string("cert-0815"), std::string("service.example"), cert, key })
        CHECK(text.find(secret) == std::string::npos);
}
