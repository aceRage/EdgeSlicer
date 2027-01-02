// The desktop's send to a Snapmaker U1 through the signed-in account (U1AccountSend), end to end against a service, a
// broker and a U1 on "the LAN" in this process (127.0.0.1): what reaches which printer, and that the LAN always comes first.

#include <catch2/catch.hpp>

#include "fake_snapmaker_account.hpp"
#include "fake_u1_server.hpp"

#include "slic3r/GUI/U1AccountSend.hpp"
#include "slic3r/GUI/U1Printers.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace SA    = Slic3r::GUI::SnapmakerAccount;
namespace Route = Slic3r::GUI::SnapmakerCloudRoute;
namespace fs    = boost::filesystem;
using nlohmann::json;

namespace {

struct GcodeFile
{
    fs::path path { fs::temp_directory_path() / fs::unique_path("u1_account_send_%%%%-%%%%.gcode") };
    GcodeFile()
    {
        boost::nowide::ofstream out(path.string(), std::ios::binary);
        out << "G28\nT0\nT1\n";
    }
    ~GcodeFile()
    {
        boost::system::error_code ec;
        fs::remove(path, ec);
    }
    void add(const std::string& text)
    {
        boost::nowide::ofstream out(path.string(), std::ios::binary | std::ios::app);
        out << text;
    }
    long long size() const { return (long long) fs::file_size(path); }
};

SnapmakerLan::FileFilament filament(int index, int tool = -1)
{
    SnapmakerLan::FileFilament f;
    f.index = index;
    f.tool  = tool;
    f.type  = "PLA";
    f.color = "#FF0000";
    return f;
}

struct Result
{
    bool        ended { false }, ok { false };
    std::string error;
    json        result = json::object();
    int         went_lan { 0 };
};

// A signed-in account whose "Garage" has the file's size, and the send to it.
struct Send
{
    FakeAccount                            fake;
    GcodeFile                              file;
    std::string                            serial { "FAKE0001" };
    std::shared_ptr<SA::Account>           account;
    std::shared_ptr<RemoteSend::Prepared>  p = std::make_shared<RemoteSend::Prepared>();
    struct Clock // the gate stays closed after a start in doubt: on by a minute for the next case
    {
        Clock()
        {
            static std::chrono::minutes ahead { 0 };
            ahead += std::chrono::minutes(2);
            U1SendGate::set_clock([at = ahead] { return std::chrono::steady_clock::now() + at; });
        }
        ~Clock()
        {
            // What is still held has run out by then; taken and let go, it leaves nothing behind for the next case.
            U1SendGate::set_clock([] { return std::chrono::steady_clock::now() + std::chrono::hours(24 * 365); });
            U1SendGate::take("FAKE0001");
            U1SendGate::set_clock({});
        }
    } clock;

    explicit Send(const std::string& mode = "print")
    {
        fake.broker->change(serial, [this](AccountPrinter& a) { a.size = file.size(); });
        account = fake.sign_in();
        account->refresh();
        p->kind               = "snapmaker";
        p->mode               = mode;
        p->lan.id             = serial;
        p->lan.name           = "Garage";
        p->printer_name       = "Garage";
        p->printer_id         = "sm:" + serial;
        p->upload.source_path = file.path;
        p->lan_filename       = "part.gcode";
        p->file_filaments     = { filament(0, 1), filament(1, 0) };
        p->mapping            = mode == "print" ? std::vector<int> { 2, 0 } : std::vector<int>();
        p->records            = false; // no app here
        p->look_every_ms      = 10;
    }
    void at(const FakeU1Server& printer)
    {
        p->lan.ip   = "127.0.0.1";
        p->lan.port = printer.port();
    }
    Result run(std::function<bool()> cancelled = {})
    {
        Result           r;
        RemoteSend::Sink sink;
        sink.progress = [](int, const std::string&) {};
        sink.done     = [&r](bool ok, const std::string& error, const json& result) {
            r.ended  = true;
            r.ok     = ok;
            r.error  = error;
            r.result = result;
        };
        U1AccountSend::run(p, account, std::move(cancelled), sink, [&r] { ++r.went_lan; });
        return r;
    }
    int started() const { return fake.broker->count(serial + " printer.print.start"); }
    int fetched() const { return fake.broker->count(serial + " server.files.pull"); }
};

FakeU1Server::Setup garage()
{
    FakeU1Server::Setup s;
    s.serial = "FAKE0001";
    s.name   = "Garage";
    return s;
}

} // namespace

TEST_CASE("U1 through the account: the file, the toolheads and one start, to the picked printer", "[U1AccountSend]")
{
    Send         s;
    const Result r = s.run();
    CHECK(r.error == "");
    REQUIRE(r.ok);
    CHECK(r.went_lan == 0);
    CHECK(s.fake.count("PUT") == 1);
    CHECK(s.fetched() == 1);
    CHECK(s.started() == 1);
    const json pull = s.fake.broker->last("FAKE0001 server.files.pull");
    CHECK(pull.value("auto_start", true) == false);
    CHECK(s.fake.broker->last("FAKE0001 printer.print.start")["filename"] == "part.gcode");
    // Filament 1 (T1) was put on toolhead 3, filament 2 (T0) on toolhead 1.
    const std::string script = s.fake.broker->last("FAKE0001 printer.gcode.script").value("script", "");
    CHECK(script.find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=0\n") != std::string::npos);
    CHECK(script.find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=2\n") != std::string::npos);
    CHECK(s.fake.broker->printer("FAKE0001").state == "printing");
    CHECK(s.fake.broker->printer("FAKE0002").state == "standby");
    CHECK(s.p->history_connection == "snapmaker_cloud");
    CHECK_FALSE(U1SendGate::held("FAKE0001"));
}

TEST_CASE("U1 through the account: filaments numbered past the fourth go to the toolheads they were put on", "[U1AccountSend]")
{
    Send s;
    s.file.add("; nozzle_diameter = 0.4,0.4,0.4,0.4\n; physical_extruder_map = 0\n");
    s.fake.broker->change(s.serial, [&](AccountPrinter& a) { a.size = s.file.size(); });
    s.p->file_filaments = { filament(1), filament(6) };
    s.p->mapping        = { -1, 0, -1, -1, -1, -1, 2 };
    const Result r      = s.run();
    CHECK(r.error == "");
    REQUIRE(r.ok);
    CHECK(s.started() == 1);
    const std::string script = s.fake.broker->last("FAKE0001 printer.gcode.script").value("script", "");
    CHECK(script.find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=0\n") != std::string::npos);
    CHECK(script.find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=6 MAP_EXTRUDER=2\n") != std::string::npos);
    CHECK(script.find("SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,2\n") != std::string::npos);
}

TEST_CASE("U1 through the account: upload only starts nothing, also while the printer prints", "[U1AccountSend]")
{
    Send s("upload");
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.state = "printing"; p.file = "other.gcode"; });
    const Result r = s.run();
    CHECK(r.error == "");
    CHECK(r.ok);
    CHECK(s.fetched() == 1);
    CHECK(s.started() == 0);
    CHECK(s.fake.broker->count("FAKE0001 printer.gcode.script") == 0);
}

TEST_CASE("U1 through the account: nothing is sent when the printer cannot take the print", "[U1AccountSend]")
{
    Send        s;
    std::string says;
    SECTION("it is printing") { s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.state = "printing"; }); says = "printing"; }
    SECTION("a toolhead is empty") { s.p->mapping = { 3, 0 }; says = "empty"; }
    SECTION("it is off") { s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { "printer.objects.query" }; }); says = "did not answer"; }
    SECTION("the account does not have it") { s.p->lan.id = "FAKE0009"; says = "does not list"; }
    SECTION("the account is signed out") { s.account->end(); says = "log in again"; }
    SECTION("a multiACE plate that prints with a changer's tool")
    {
        s.file.add("; nozzle_diameter = 0.4,0.4,0.4,0.4\n; physical_extruder_map = 0,1,2,3,0,0,0,0\n");
        s.p->file_filaments[0].tool = 4;
        says = "multiACE";
    }
    SECTION("a tool past the toolheads in a file that does not say what it is for") { s.p->file_filaments[0].tool = 4; says = "network"; }
    SECTION("another send has the printer")
    {
        const auto   hold = U1SendGate::take("fake0001"); // however it is spelled
        const Result r    = s.run();
        CHECK(r.error.find("already being sent") != std::string::npos);
        CHECK(s.fake.count("PUT") == 0);
        says = "";
    }
    const Result r = s.run();
    if (!says.empty()) {
        CAPTURE(r.error);
        CHECK(r.ended);
        CHECK_FALSE(r.ok);
        CHECK(r.error.find(says) != std::string::npos);
        CHECK(boost::algorithm::icontains(r.error, "nothing was sent"));
        CHECK(r.error.find("FAKE000") == std::string::npos);
        CHECK(s.fake.count("PUT") == 0);
        CHECK(s.fetched() == 0);
        CHECK(s.started() == 0);
    }
}

TEST_CASE("U1 known both ways: while it answers on the LAN the account is not used", "[U1AccountSend]")
{
    Send         s;
    FakeU1Server lan(garage());
    s.at(lan);
    const size_t before = s.fake.asked();
    const Result r      = s.run();
    CHECK(r.error == "");
    CHECK(r.ok);
    CHECK(r.went_lan == 1);
    CHECK(lan.actions().size() == 3);
    CHECK(s.fake.asked() == before);
    CHECK(s.fake.broker->connections() == 0);
    CHECK(s.p->history_connection == "snapmaker_lan");
}

TEST_CASE("U1 known both ways: silent on the LAN, and another printer at its address", "[U1AccountSend]")
{
    Send                s;
    FakeU1Server::Setup setup = garage();
    SECTION("another U1 has the address now") { setup.serial = "FAKE0077"; }
    SECTION("something else has it") { setup.product_info = false; }
    FakeU1Server lan(setup);
    s.at(lan);
    const Result r = s.run();
    CHECK(r.error == "");
    CHECK(r.ok);
    CHECK(r.went_lan == 0);
    CHECK(lan.actions().empty());
    CHECK(s.started() == 1);
}

TEST_CASE("U1 known both ways: back on the LAN right before the upload", "[U1AccountSend]")
{
    Send                s;
    FakeU1Server::Setup setup = garage();
    setup.serial              = "FAKE0077"; // "silent": not this printer
    FakeU1Server lan(setup);
    s.at(lan);
    std::atomic<int> looks { 0 };
    s.fake.broker->after = [&](const std::string&, const std::string& method) {
        if (method == "printer.objects.query" && ++looks == 2) // the run's own look, the last one before the file leaves
            lan.change([](FakeU1Server::Setup& now) { now.serial = "FAKE0001"; });
    };
    SECTION("the file goes there, and the print starts there")
    {
        const Result r = s.run();
        CHECK(r.error == "");
        CHECK(r.ok);
        CHECK(r.result.value("route", "") == "lan");
        CHECK(r.went_lan == 1);
        CHECK(lan.actions().size() == 3);
        CHECK(s.p->history_connection == "snapmaker_lan");
    }
    SECTION("but it cannot print there: nothing is sent, either way")
    {
        lan.change([](FakeU1Server::Setup& now) { now.state = "printing"; now.file = "other.gcode"; });
        const Result r = s.run();
        CHECK_FALSE(r.ok);
        CHECK(r.error.find("printing") != std::string::npos);
        CHECK(r.error.find("Nothing was sent.") != std::string::npos);
        CHECK(r.went_lan == 0);
        CHECK(lan.actions().empty());
    }
    CHECK(s.fake.count("PUT") == 0);
    CHECK(s.fetched() == 0);
    CHECK(s.started() == 0);
    CHECK_FALSE(U1SendGate::held("FAKE0001"));
}

TEST_CASE("U1 through the account: a start without an answer", "[U1AccountSend][U1SendGate]")
{
    Send s;
    SECTION("the printer prints all the same: said so, and asked once")
    {
        s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { "printer.print.start" }; });
        SECTION("the broker hangs up") { s.fake.broker->after = [&s](const std::string&, const std::string& m) { if (m == "printer.print.start") s.fake.broker->hang_up(); }; }
        const Result r = s.run();
        CHECK(r.error == "");
        CHECK(r.ok);
        CHECK(s.started() == 1);
    }
    SECTION("nobody knows: the person is told to look, and the gate stays closed")
    {
        s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.prints = false; });
        s.fake.broker->break_on("printer.print.start");
        const Result r = s.run();
        CHECK_FALSE(r.ok);
        CHECK(r.result.value("start_in_doubt", false));
        CHECK(r.error.find("Look at the printer") != std::string::npos);
        CHECK(s.started() == 1);
        CHECK(U1SendGate::held("FAKE0001"));
        const Result again = s.run();
        CHECK_FALSE(again.ok);
        CHECK(s.started() == 1);
        CHECK(s.fake.count("PUT") == 1);
    }
}

TEST_CASE("U1 through the account: a Work List job's start in doubt closes the gate as well", "[U1AccountSend][U1SendGate]")
{
    // What the Work List hands to RemoteSend: a session, and no storage of its own but the app's. Here the fake's.
    Send s;
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.refuses = { "printer.print.start" }; p.prints = false; });
    s.p->cloud         = true;
    s.p->cloud_serial  = "FAKE0001";
    s.p->cloud_session = s.account->session_for("FAKE0001");
    s.p->cloud_storage = s.account->storage();
    s.p->toolheads     = std::vector<SnapmakerLan::Toolhead>(4);
    bool             doubt = false;
    RemoteSend::Sink sink;
    sink.progress = [](int, const std::string&) {};
    sink.done     = [&doubt](bool, const std::string&, const json& result) { doubt = result.value("start_in_doubt", false); };
    RemoteSend::run_on_lan(s.p, sink);
    CHECK(doubt);
    CHECK(U1SendGate::held("FAKE0001"));
}

TEST_CASE("U1 through the account: cancelling", "[U1AccountSend]")
{
    Send              s;
    std::atomic<bool> stop { false };
    SECTION("before anything was sent") { stop = true; }
    SECTION("while the file is stored") { s.fake.during = [&stop](const std::string& what) { if (what == "PUT") stop = true; }; }
    SECTION("while the printer fetches it") { s.fake.broker->after = [&stop](const std::string&, const std::string& m) { if (m == "server.files.pull") stop = true; }; }
    const Result r = s.run([&stop] { return stop.load(); });
    CHECK(r.ended);
    CHECK_FALSE(r.ok);
    CHECK(r.error == "");
    CHECK(s.started() == 0);
    CHECK_FALSE(U1SendGate::held("FAKE0001"));
}

TEST_CASE("U1 through the account: the connection is lost while the printer fetches the file", "[U1AccountSend]")
{
    Send s;
    s.fake.broker->change("FAKE0001", [](AccountPrinter& p) { p.silent = { "server.files.pull" }; });
    s.fake.broker->break_on("server.files.pull");
    const Result r = s.run();
    CHECK_FALSE(r.ok);
    CAPTURE(r.error);
    CHECK(r.error.find("nothing was started") != std::string::npos);
    CHECK(s.fetched() == 1);
    CHECK(s.started() == 0);
}

TEST_CASE("U1 through the account: what the dialog shows of a printer", "[U1AccountSend]")
{
    Send             s;
    const auto       look = U1AccountSend::look_at(*s.account, "FAKE0001", "Garage", { filament(0) }, s.file.path.string());
    CHECK(look.refusal == "");
    CHECK(look.status.online);
    CHECK(look.status.state == "standby");
    REQUIRE(look.heads.size() == 4);
    CHECK(look.heads[2].type == "PETG");
    CHECK_FALSE(look.heads[3].loaded);
    REQUIRE(look.mapping.size() == 1);
    CHECK(look.mapping[0] == 0);
    CHECK_FALSE(look.there); // not on the LAN

    const size_t asked = s.fake.asked();
    CHECK_FALSE(U1AccountSend::look_at(*s.account, "FAKE0001", "Garage", { filament(0, 5) }, s.file.path.string()).refusal.empty());
    CHECK(s.fake.asked() == asked); // refused without asking anybody
    CHECK_FALSE(U1AccountSend::look_at(*s.account, "FAKE0009", "Nobody", { filament(0) }, "").refusal.empty());
}
