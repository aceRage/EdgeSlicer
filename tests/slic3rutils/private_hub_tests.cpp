#include <catch2/catch.hpp>

#include "common_func/PrivateHubGuard.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/Utils/PrivateHubRules.hpp"
#include "slic3r/Utils/WorkList.hpp"

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <process.h>
#endif

// The private phone hub of an agent's test copy: when there may be one, which ports it may use, what it answers, and
// (tag [PrivateHubStart]) one started in this process on a scratch folder.

using namespace Slic3r;
using nlohmann::json;

namespace {

struct Scratch
{
    std::filesystem::path path;
    Scratch() : path(std::filesystem::u8path((boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("private_hub_%%%%%%%%")).string()))
    {
        std::filesystem::create_directories(path);
    }
    ~Scratch()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

void mark(const std::filesystem::path& folder, const std::filesystem::path& named, const std::string& first = PrivateHubGuard::MARKER_FIRST_LINE)
{
    std::ofstream(folder / PrivateHubGuard::MARKER_NAME, std::ios::binary) << first << "\n" << named.u8string() << "\n";
}

PrivateHubGuard::Facts all_good()
{
    PrivateHubGuard::Facts f;
    f.option = f.test_mode = f.windows = f.scratch = true;
    return f;
}

} // namespace

TEST_CASE("private hub: only with the option, in agent test mode, on a folder the launcher made", "[PrivateHub]")
{
    CHECK(PrivateHubGuard::allowed(all_good()));

    PrivateHubGuard::Facts f = all_good();
    f.option = false;
    CHECK_FALSE(PrivateHubGuard::allowed(f));
    CHECK(PrivateHubGuard::refusal(f).empty()); // nothing asked for, nothing to refuse
    f = all_good();
    f.test_mode = false;
    CHECK(PrivateHubGuard::refusal(f).find("--mcp") != std::string::npos);
    f = all_good();
    f.hub = true;
    CHECK(PrivateHubGuard::refusal(f).find("--hub") != std::string::npos);
    f = all_good();
    f.windows = false;
    CHECK_FALSE(PrivateHubGuard::refusal(f).empty());
    f = all_good();
    f.scratch = false;
    CHECK(PrivateHubGuard::refusal(f).find(PrivateHubGuard::MARKER_NAME) != std::string::npos);
}

TEST_CASE("private hub: the launcher's marker names its own folder", "[PrivateHub]")
{
    Scratch    scratch;
    const auto dir = scratch.path / "dd", other = scratch.path / "copy";
    std::filesystem::create_directories(dir);
    std::filesystem::create_directories(other);
    CHECK_FALSE(PrivateHubGuard::made_by_launcher({}));
    CHECK_FALSE(PrivateHubGuard::made_by_launcher(dir));
    mark(dir, dir);
    CHECK(PrivateHubGuard::made_by_launcher(dir));
    CHECK(PrivateHubGuard::made_by_launcher(dir / ".." / "dd"));
    // A copied folder brings the marker of the one it was copied from.
    mark(other, dir);
    CHECK_FALSE(PrivateHubGuard::made_by_launcher(other));
    mark(dir, "dd");
    CHECK_FALSE(PrivateHubGuard::made_by_launcher(dir));
    mark(dir, dir, "something else");
    CHECK_FALSE(PrivateHubGuard::made_by_launcher(dir));
}

TEST_CASE("private hub: never a port of the phone hub or another EdgeSlicer service", "[PrivateHub]")
{
    for (int port = 13640; port <= 13659; ++port)
        CHECK_FALSE(PrivateHubGuard::port_allowed(port));
    for (int port = 8555; port <= 8574; ++port)
        CHECK_FALSE(PrivateHubGuard::port_allowed(port));
    for (int port : {13618, 13619, 0, -1, 65536})
        CHECK_FALSE(PrivateHubGuard::port_allowed(port));
    for (int port : {8554, 8575, 13639, 13660, 49152, 65535})
        CHECK(PrivateHubGuard::port_allowed(port));
}

TEST_CASE("private hub: it answers the named routes and no other", "[PrivateHub]")
{
    using PrivateHubRules::route_allowed;
    for (const char* path : {"/hub/info", "/hub/instances", "/hub/state", "/hub/events", "/hub/printers", "/hub/worklist", "/hub/worklist/history"})
        CHECK(route_allowed(true, "GET", path));
    for (const char* path : {"/hub/event", "/hub/worklist/jobs", "/hub/worklist/jobs/j1", "/hub/worklist/jobs/j1/move", "/hub/worklist/jobs/j1/remove",
                             "/hub/worklist/pause", "/hub/worklist/settings", "/hub/worklist/printers/sm:TEST-1/plate_clear",
                             "/hub/worklist/printers/sm:TEST-1/rule", "/hub/printers/sm:TEST-1/forget"})
        CHECK(route_allowed(true, "POST", path));
    // What reaches another program, a phone, a camera or a printer, and what ends a hub.
    for (const char* path : {"/hub/quit", "/hub/phone", "/hub/newlink", "/hub/remote", "/hub/new", "/hub/state", "/hub/discover", "/hub/notify", "/hub/push",
                             "/hub/apppush", "/hub/cameras", "/hub/instances/1/quit", "/hub/worklist/jobs/j1/start", "/hub/worklist/jobs/j1/handoff",
                             "/hub/worklist/jobs/j1/payload", "/hub/worklist/tickets/redeem", "/hub/worklist/jobs/", "/relay/h264", "/hub/"}) {
        INFO(path);
        CHECK_FALSE(route_allowed(true, "POST", path));
    }
    for (const char* path : {"/hub/", "/hub/remote", "/hub/qrcode", "/hub/discover", "/relay/h264", "/hub/info/../quit"})
        CHECK_FALSE(route_allowed(true, "GET", path));
    CHECK_FALSE(route_allowed(true, "PUT", "/hub/worklist/jobs"));

    CHECK(PrivateHubRules::without_token("/r/abc/state") == "/state");
    CHECK(PrivateHubRules::without_token("/state").empty());
    CHECK(PrivateHubRules::without_token("/r/abc").empty());
    for (const char* path : {"/state", "/summary", "/api/instances", "/worklist", "/i/12/api/plates", "/i/12/api/info"})
        CHECK(route_allowed(false, "GET", path));
    for (const char* path : {"/i/12/api/plates/add", "/i/12/api/slice", "/i/12/api/plates/0/rename", "/worklist/pause"})
        CHECK(route_allowed(false, "POST", path));
    for (const char* path : {"/pair", "/i/12/api/send", "/i/12/api/send/preview", "/i/12/api/quit", "/i/12/api/window", "/i/12/api/printers/x/control",
                             "/i/12/api/project/open", "/i/12/api/plates/0/send", "/i/x/api/slice", "/api/instances/open", "/push/subscribe", "/discover/pair",
                             "/printers/x/forget", "/worklist/jobs/j1/start", ""}) {
        INFO(path);
        CHECK_FALSE(route_allowed(false, "POST", path));
    }
    for (const char* path : {"/stream.html", "/api/ws", "/mosaic", "/bambu", "/ff", "/printers/x/camera", "/i/12/api/printers", "", "/"}) {
        INFO(path);
        CHECK_FALSE(route_allowed(false, "GET", path));
    }
}

TEST_CASE("private hub: made-up printers are Work List lanes with ids of their own and no address", "[PrivateHub]")
{
    const long long now   = 1900000000;
    const auto      three = PrivateHubRules::check_printers(json::parse(R"([
        {"name": "U1 one", "model": "Snapmaker U1", "nozzles": [0.4, 0.4]},
        {"name": "Bambu two", "model": "Bambu Lab X1 Carbon", "kind": "bambu", "state": "finished", "age_s": 30, "job": "cube"},
        {"name": "Klipper three", "model": "Voron 2.4", "kind": "printhost", "host_type": "moonraker", "state": "failed", "error": "out of filament"}])"));
    REQUIRE(three.ok);
    json answer{{"printers", json::array()}, {"configured", json::array()}};
    PrivateHubRules::add_rows(answer, three.list, now);
    REQUIRE(answer["printers"].size() == 3);
    CHECK(answer["configured"] == json::array({"sm:TEST-1", "TEST0002", "ph:TEST-3"}));
    for (const json& row : answer["printers"]) {
        const WorkList::Printer p = WorkList::printer_from_row(row, now);
        CHECK(WorkList::valid_target_id(p.id));
        CHECK(WorkList::capability(p).can_target);
        CHECK(p.watched);
        CHECK(p.online);
        for (const char* key : {"ip", "url", "host", "access_code", "dev_ip"})
            CHECK_FALSE(row.contains(key));
    }
    const WorkList::Printer first = WorkList::printer_from_row(answer["printers"][0], now), second = WorkList::printer_from_row(answer["printers"][1], now),
                            third = WorkList::printer_from_row(answer["printers"][2], now);
    CHECK(first.state == "idle");
    CHECK(first.nozzles == std::vector<double>{0.4, 0.4});
    CHECK(second.state == "finished");
    CHECK(second.status_at == now - 30);
    CHECK(second.job == "cube");
    CHECK(third.has_error);

    json not_an_answer = json::array();
    PrivateHubRules::add_rows(not_an_answer, three.list, now);
    CHECK(not_an_answer.empty());

    for (const char* bad : {R"({})", R"([1])", R"([{"name": "x"}])", R"([{"name": "x", "model": "y", "ip": "192.0.2.1"}])", R"([{"name": "x", "model": "y", "id": "real"}])",
                            R"([{"name": "http://192.0.2.1/", "model": "y"}])", R"([{"name": "x", "model": "y", "state": "sleeping"}])",
                            R"([{"name": "x", "model": "y", "kind": "connect"}])", R"([{"name": "x", "model": "y", "nozzles": ["0.4"]}])",
                            R"([{"name": "x", "model": "y", "age_s": -1}])"}) {
        INFO(bad);
        const auto refused = PrivateHubRules::check_printers(json::parse(bad));
        CHECK_FALSE(refused.ok);
        CHECK_FALSE(refused.why.empty());
    }
    CHECK_FALSE(PrivateHubRules::check_printers(json(std::vector<json>(17, json{{"name", "x"}, {"model", "y"}}))).ok);
}

#ifdef _WIN32
TEST_CASE("private hub: runs in this process on loopback, touches no other hub, and ends", "[PrivateHub][PrivateHubStart]")
{
    namespace asio = boost::asio;
    using tcp      = asio::ip::tcp;
    using namespace Slic3r::GUI;

    const std::string old_dir = data_dir();
    Scratch           scratch;
    const auto        dir = scratch.path / "dd";
    std::filesystem::create_directories(dir / "hub");
    set_data_dir(dir.u8string());
    struct Restore
    {
        std::string dir;
        ~Restore()
        {
            RemoteHub::PrivateHub::stop();
            RemoteHub::Testing::private_hub_off();
            set_data_dir(dir);
        }
    } restore{old_dir};

    // Not in test mode, then not a folder of the launcher's: no hub.
    CHECK_FALSE(RemoteHub::PrivateHub::enable().empty());
    AgentTestMode::ScopedForTests test_mode;
    CHECK_FALSE(RemoteHub::PrivateHub::enable().empty());
    CHECK_FALSE(RemoteHub::PrivateHub::on());
    CHECK(RemoteHub::PrivateHub::request(true, "GET", "/hub/info", "").first == 0);

    // Another hub's record in the folder, as if one had run here: a listener that must never hear from us.
    asio::io_context other_io;
    tcp::acceptor    other(other_io, tcp::endpoint(asio::ip::address_v4::loopback(), 0));
    other.non_blocking(true);
    const std::string token(32, 'a');
    const json        record{{"pid", 4}, {"port", other.local_endpoint().port()}, {"admin_port", other.local_endpoint().port()}, {"secret", token},
                             {"token", token}, {"phone", true}, {"remote_on", true}, {"exe", "C:\\other\\EdgeSlicer.exe"}};
    { boost::nowide::ofstream((dir / "hub" / "hub.json").string()) << record.dump(); }
    { boost::nowide::ofstream((dir / "hub" / "settings.json").string()) << json{{"token", token}, {"phone", true}, {"remote_on", true}}.dump(); }

    mark(dir, dir);
    REQUIRE(RemoteHub::PrivateHub::enable().empty());
    const RemoteHub::Info info = RemoteHub::ensure_running(token, true);
    const json            st   = RemoteHub::PrivateHub::state();
    INFO(st.dump());
    REQUIRE(st.value("running", false));
    CHECK(info.alive);
    CHECK_FALSE(info.phone);
    const int port = st["port"], admin = st["admin_port"];
    CHECK(PrivateHubGuard::port_allowed(port));
    CHECK(PrivateHubGuard::port_allowed(admin));
    CHECK(port != admin);
    CHECK(st["pid"] == (long) ::_getpid());

    // The switches of the PC's hub do nothing here.
    CHECK_FALSE(RemoteHub::set_phone(true, token).phone);
    RemoteHub::quit();
    CHECK(RemoteHub::PrivateHub::state().value("running", false));
    CHECK(RemoteHub::ensure_running("", true).alive);
    CHECK(RemoteHub::PrivateHub::state()["port"] == port);

    auto ask = [](int to, const std::string& request) {
        asio::io_context io;
        tcp::socket      s(io);
        s.connect(tcp::endpoint(asio::ip::address_v4::loopback(), (unsigned short) to));
        asio::write(s, asio::buffer(request + "Host: 127.0.0.1\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
        std::string               answer;
        boost::system::error_code ec;
        asio::read(s, asio::dynamic_buffer(answer), ec);
        return answer.substr(0, answer.find('\r'));
    };
    // From outside its process: no secret, no link.
    CHECK(ask(admin, "POST /hub/quit HTTP/1.1\r\n").find(" 200") == std::string::npos);
    CHECK(ask(admin, "GET /hub/worklist HTTP/1.1\r\n").find(" 200") == std::string::npos);
    CHECK(ask(port, "GET /r/" + token + "/state HTTP/1.1\r\n").find(" 200") == std::string::npos);
    CHECK(RemoteHub::PrivateHub::state().value("running", false));

    using RemoteHub::PrivateHub::request;
    for (const char* path : {"/hub/quit", "/hub/phone?on=1", "/hub/remote?on=1"})
        CHECK(request(true, "POST", path, "").first == 403);
    CHECK(request(false, "GET", "/state", "").first == 200);
    CHECK(request(true, "GET", "/hub/info", "").second.find(token) == std::string::npos);

    // The Work List is this copy's own and can be changed.
    const auto list = request(true, "GET", "/hub/worklist", "");
    REQUIRE(list.first == 200);
    const auto paused = request(true, "POST", "/hub/worklist/pause", json{{"paused", true}, {"rev", json::parse(list.second)["rev"]}}.dump());
    CHECK(paused.first == 200);
    CHECK(json::parse(request(true, "GET", "/hub/worklist", "").second)["paused"] == true);
    CHECK_FALSE(RemoteHub::PrivateHub::set_printers(json::parse(R"([{"name": "x", "model": "y", "ip": "192.0.2.1"}])")).empty());

    RemoteHub::PrivateHub::stop();
    CHECK_FALSE(RemoteHub::PrivateHub::state().value("running", true));
    CHECK_FALSE(RemoteHub::ensure_running("", false).alive); // not started again
    for (int closed : {port, admin}) {
        asio::io_context          io;
        tcp::acceptor             a(io, tcp::v4());
        boost::system::error_code ec;
        a.bind(tcp::endpoint(asio::ip::address_v4::loopback(), (unsigned short) closed), ec);
        CHECK_FALSE(ec);
    }
    // Nobody spoke to the other hub, and its record is as it was.
    tcp::socket               heard(other_io);
    boost::system::error_code nobody;
    other.accept(heard, nobody);
    CHECK(nobody == asio::error::would_block);
    std::ifstream kept(dir / "hub" / "hub.json", std::ios::binary);
    CHECK(json::parse(kept) == record);
}
#endif
