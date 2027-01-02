// The desktop's send to a Snapmaker U1 added by IP address (U1LanSend), end to end against a U1's Moonraker in this
// process (fake_u1_server.hpp, 127.0.0.1): what reaches the printer, in which order, and when nothing does.

#include <catch2/catch.hpp>

#include "fake_u1_server.hpp"

#include "slic3r/GUI/SnapmakerLan.hpp"
#include "slic3r/GUI/U1LanSend.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <thread>

using namespace Slic3r;
using namespace Slic3r::GUI;
namespace fs = boost::filesystem;
using nlohmann::json;
using SnapmakerLan::MapFault;

namespace {

SnapmakerLan::FileFilament filament(int index, int tool = -1, double nozzle = 0., const std::string& flow = "")
{
    SnapmakerLan::FileFilament f;
    f.index  = index;
    f.tool   = tool;
    f.type   = "PLA";
    f.color  = "#FF0000";
    f.nozzle = nozzle;
    f.flow   = flow;
    return f;
}

SnapmakerLan::Toolhead head(int index, bool loaded = true, double nozzle = 0.4, const std::string& flow = "standard")
{
    SnapmakerLan::Toolhead t;
    t.index  = index;
    t.type   = "PLA";
    t.color  = "#FF0000";
    t.loaded = loaded;
    t.nozzle = nozzle;
    t.flow   = flow;
    return t;
}

struct ScratchFile
{
    fs::path path { fs::temp_directory_path() / fs::unique_path("u1_lan_send_%%%%-%%%%.gcode") };
    explicit ScratchFile(size_t bytes = 64)
    {
        boost::nowide::ofstream out(path.string(), std::ios::binary);
        out << "G28\nT0\nT1\n" << std::string(bytes, ';') << "\n";
    }
    ~ScratchFile()
    {
        boost::system::error_code ec;
        fs::remove(path, ec);
    }
};

// A send of two filaments the project put on each other's tool: the G-code's T1 is filament 1, its T0 filament 2.
std::shared_ptr<RemoteSend::Prepared> send_to(const FakeU1Server& printer, const std::string& serial, const ScratchFile& file,
                                              const std::string& mode, std::vector<int> mapping = { 2, 0 })
{
    auto p                 = std::make_shared<RemoteSend::Prepared>();
    p->kind                = "snapmaker";
    p->mode                = mode;
    p->lan.id              = serial;
    p->lan.name            = "Workshop";
    p->lan.ip              = "127.0.0.1";
    p->lan.port            = printer.port();
    p->printer_name        = "Workshop";
    p->printer_id          = "sm:" + serial;
    p->upload.source_path  = file.path;
    p->lan_filename        = "part.gcode";
    p->file_filaments      = { filament(0, 1), filament(1, 0) };
    p->mapping             = std::move(mapping);
    p->records             = false; // no app here
    p->look_every_ms       = 20;
    return p;
}

struct Outcome
{
    bool        ended { false }, ok { false };
    std::string error;
    json        result = json::object();
};

Outcome run(const std::shared_ptr<RemoteSend::Prepared>& p, std::function<bool()> cancelled = {})
{
    Outcome          o;
    RemoteSend::Sink sink;
    sink.progress = [](int, const std::string&) {};
    sink.done     = [&o](bool ok, const std::string& error, const json& result) {
        o.ended  = true;
        o.ok     = ok;
        o.error  = error;
        o.result = result;
    };
    U1LanSend::run(p, std::move(cancelled), sink);
    return o;
}

FakeU1Server::Setup u1(const std::string& serial)
{
    FakeU1Server::Setup s;
    s.serial = serial;
    return s;
}

} // namespace

TEST_CASE("U1 send by IP: what stands against a mapping, worst first", "[SnapmakerLan][U1LanSend]")
{
    using Kind = MapFault::Kind;
    const std::vector<SnapmakerLan::Toolhead> heads = { head(0), head(1, false), head(2, true, 0.6) };
    const std::vector<SnapmakerLan::FileFilament> files = { filament(0, -1, 0.4), filament(1, -1, 0.4), filament(2, -1, 0.4) };

    CHECK(SnapmakerLan::mapping_faults(files, { 0, 0, 0 }, heads).empty());

    const std::vector<MapFault> faults = SnapmakerLan::mapping_faults(files, { 1, 2, 7 }, heads);
    REQUIRE(faults.size() == 3);
    CHECK(faults[0].kind == Kind::NoSuchToolhead);
    CHECK(faults[0].filament == 2);
    CHECK(faults[1].kind == Kind::Nozzle);
    CHECK(faults[1].filament == 1);
    CHECK_FALSE(faults[1].detail.empty());
    CHECK(faults[2].kind == Kind::Empty);
    CHECK(faults[2].toolhead == 1);

    // A mapping that is too short leaves filaments without a toolhead; one the plate does not use needs none.
    REQUIRE(SnapmakerLan::mapping_faults(files, { 0 }, heads).size() == 2);
    CHECK(SnapmakerLan::mapping_faults(files, { 0 }, heads)[0].kind == Kind::Unmapped);
    std::vector<SnapmakerLan::FileFilament> one_used = files;
    one_used[1].used = one_used[2].used = false;
    CHECK(SnapmakerLan::mapping_faults(one_used, { 0 }, heads).empty());

    // A High Flow slice on a Standard nozzle; the other way round is fine.
    const auto flow = SnapmakerLan::mapping_faults({ filament(0, -1, 0.4, "high_flow") }, { 0 }, heads);
    REQUIRE(flow.size() == 1);
    CHECK(flow[0].kind == Kind::Nozzle);
    CHECK(SnapmakerLan::mapping_faults({ filament(0, -1, 0.4, "standard") }, { 0 }, { head(0, true, 0.4, "high_flow") }).empty());
}

TEST_CASE("U1 send by IP: upload, the mapping by the G-code's tools, then the start", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server printer(u1("FAKE0101"));
    ScratchFile  file;
    const auto   p = send_to(printer, "FAKE0101", file, "print");
    p->unload_at_end = true;
    const Outcome o = run(p);
    CHECK(o.error == "");
    CHECK(o.ok);

    const std::vector<std::string> actions = printer.actions();
    REQUIRE(actions.size() == 3);
    CHECK(actions[0] == "upload part.gcode");
    // Filament 1 (T1) was put on toolhead 3, filament 2 (T0) on toolhead 1.
    CHECK(actions[1].find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=0\n") != std::string::npos);
    CHECK(actions[1].find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=2\n") != std::string::npos);
    CHECK(actions[1].find("SET_PRINT_USED_EXTRUDERS EXTRUDERS=0,2\n") != std::string::npos);
    CHECK(actions[1].find("END_UNLOAD_FILAMENT") != std::string::npos);
    CHECK(actions[2] == "start part.gcode");
    CHECK(printer.last_upload().find("name=\"print\"") != std::string::npos);
    CHECK(printer.last_upload().find("G28\nT0\nT1\n") != std::string::npos);
}

TEST_CASE("U1 send by IP: upload only starts nothing, also while the printer prints", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server::Setup setup = u1("FAKE0102");
    setup.state               = "printing";
    FakeU1Server  printer(setup);
    ScratchFile   file;
    const Outcome o = run(send_to(printer, "FAKE0102", file, "upload", {}));
    CHECK(o.ok);
    CHECK(printer.actions() == std::vector<std::string>{ "upload part.gcode" });
}

TEST_CASE("U1 send by IP: nothing is sent when the printer cannot take the print", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server::Setup setup = u1("FAKE0103");
    std::string         expected = "FAKE0103";
    std::string         mode     = "print";
    std::vector<int>    mapping  = { 2, 0 };
    std::string         says;

    SECTION("it is printing") { setup.state = "printing"; setup.file = "other.gcode"; says = "other.gcode"; }
    SECTION("it is paused") { setup.state = "paused"; says = "paused"; }
    SECTION("it does not say what it is doing") { setup.state = ""; }
    SECTION("another U1 has the address") { expected = "FAKE9999"; says = "another U1"; }
    SECTION("another U1 has the address, upload only") { expected = "FAKE9999"; mode = "upload"; says = "another U1"; }
    SECTION("something else has the address") { setup.product_info = false; }
    SECTION("it is another model") { setup.model = "Snapmaker J1"; }
    SECTION("it asks for a login") { setup.login = true; }
    SECTION("a toolhead is empty") { mapping = { 3, 0 }; says = "empty"; }
    SECTION("a filament has no toolhead") { mapping = { 2, -1 }; says = "Filament 2"; }

    FakeU1Server  printer(setup);
    ScratchFile   file;
    const Outcome o = run(send_to(printer, expected, file, mode, mapping));
    CHECK(o.ended);
    CHECK_FALSE(o.ok);
    CAPTURE(o.error);
    CHECK(o.error.find("Nothing was sent.") != std::string::npos);
    CHECK(o.error.find(says) != std::string::npos);
    CHECK(o.error.find(expected) == std::string::npos); // no serial number in a message
    CHECK(printer.actions().empty());
}

TEST_CASE("U1 send by IP: a printer that changed during the upload is not started", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server printer(u1("FAKE0104"));
    SECTION("another printer answers") { printer.after_upload = [](FakeU1Server::Setup& s) { s.serial = "FAKE9999"; }; }
    SECTION("somebody started a print") { printer.after_upload = [](FakeU1Server::Setup& s) { s.state = "printing"; }; }
    ScratchFile   file;
    const Outcome o = run(send_to(printer, "FAKE0104", file, "print"));
    CHECK_FALSE(o.ok);
    CHECK(o.error.find("the print was not started") != std::string::npos);
    CHECK(o.result.value("uploaded", false));
    CHECK(printer.actions() == std::vector<std::string>{ "upload part.gcode" }); // no mapping either
}

TEST_CASE("U1 send by IP: a refused mapping starts nothing", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server::Setup setup = u1("FAKE0105");
    setup.refuse_mapping      = true;
    FakeU1Server  printer(setup);
    ScratchFile   file;
    const Outcome o = run(send_to(printer, "FAKE0105", file, "print"));
    CHECK_FALSE(o.ok);
    CHECK(o.error.find("mapping refused") != std::string::npos);
    const std::vector<std::string> actions = printer.actions();
    REQUIRE(actions.size() == 2);
    CHECK(actions[1].compare(0, 6, "script") == 0);
}

TEST_CASE("U1 send by IP: leveling, flow calibration and time-lapse, as ticked", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server printer(u1("FAKE0110"));
    ScratchFile  file;
    const auto   p = send_to(printer, "FAKE0110", file, "print");
    std::string  line = "SET_PRINT_PREFERENCES BED_LEVEL=0 FLOW_CALIBRATE=0 TIME_LAPSE_CAMERA=0";
    SECTION("none") {}
    SECTION("leveling and time-lapse")
    {
        p->preferences = { true, false, true };
        line           = "SET_PRINT_PREFERENCES BED_LEVEL=1 FLOW_CALIBRATE=0 TIME_LAPSE_CAMERA=1";
    }
    SECTION("flow calibration")
    {
        p->preferences = { false, true, false };
        line           = "SET_PRINT_PREFERENCES BED_LEVEL=0 FLOW_CALIBRATE=1 TIME_LAPSE_CAMERA=0";
    }
    CHECK(run(p).ok);
    const std::vector<std::string> actions = printer.actions();
    REQUIRE(actions.size() == 3);
    CHECK(actions[1].find(line) != std::string::npos);
}

TEST_CASE("U1 send by IP: one send per printer at a time", "[SnapmakerLan][U1LanSend][U1SendGate]")
{
    FakeU1Server printer(u1("FAKE0111")), other(u1("FAKE0112"));
    ScratchFile  file;

    SECTION("a second one is refused while the first is under way")
    {
        const auto    hold = U1SendGate::take("FAKE0111");
        const Outcome o    = run(send_to(printer, "FAKE0111", file, "print"));
        CHECK_FALSE(o.ok);
        CHECK(o.error == "A print is already being sent to \"Workshop\". Nothing was sent.");
        CHECK(printer.actions().empty());
        CHECK(run(send_to(other, "FAKE0112", file, "print")).ok); // another printer is not held up
    }
    SECTION("the Work List's and the phone's sends meet the same gate, and the job goes back to Waiting")
    {
        const auto       hold = U1SendGate::take("FAKE0111");
        Outcome          o;
        RemoteSend::Sink sink;
        sink.progress = [](int, const std::string&) {};
        sink.done     = [&o](bool ok, const std::string& error, const json& result) { o = { true, ok, error, result }; };
        RemoteSend::run_on_lan(send_to(printer, "FAKE0111", file, "print"), sink);
        CHECK(o.ended);
        CHECK_FALSE(o.ok);
        CHECK(o.result.value("returned", false));
        CHECK_FALSE(o.result.value("uploaded", false));
        CHECK(printer.actions().empty());
    }
    SECTION("it is free again after a send, and after one that failed")
    {
        CHECK(run(send_to(printer, "FAKE0111", file, "upload", {})).ok);
        CHECK_FALSE(U1SendGate::held("FAKE0111"));
        printer.change([](FakeU1Server::Setup& s) { s.refuse_mapping = true; });
        CHECK_FALSE(run(send_to(printer, "FAKE0111", file, "print")).ok);
        CHECK_FALSE(U1SendGate::held("FAKE0111"));
    }
    SECTION("two at once: one start")
    {
        const auto       a = send_to(printer, "FAKE0111", file, "print"), b = send_to(printer, "FAKE0111", file, "print");
        std::atomic<int> good { 0 };
        std::thread      one([&] { good += run(a).ok ? 1 : 0; }), two([&] { good += run(b).ok ? 1 : 0; });
        one.join();
        two.join();
        CHECK(good.load() == 1);
        int starts = 0;
        for (const std::string& a : printer.actions())
            starts += a.compare(0, 5, "start") == 0 ? 1 : 0;
        CHECK(starts == 1);
    }
}

TEST_CASE("U1 send by IP: a start the printer does not confirm is never sent twice", "[SnapmakerLan][U1LanSend][U1SendGate]")
{
    const std::string   serial = "FAKE0113";
    FakeU1Server::Setup setup  = u1(serial);
    auto                clock  = std::make_shared<std::atomic<long long>>(0);
    const auto          zero   = std::chrono::steady_clock::now();
    U1SendGate::set_clock([clock, zero] { return zero + std::chrono::seconds(clock->load()); });
    ScratchFile file;
    auto starts = [](const FakeU1Server& printer) {
        int n = 0;
        for (const std::string& a : printer.actions())
            n += a.compare(0, 5, "start") == 0 ? 1 : 0;
        return n;
    };

    SECTION("no answer, and it does not print: look at the printer, and nothing more for a minute")
    {
        setup.start_answer = 0;
        setup.start_prints = false;
        FakeU1Server  printer(setup);
        const Outcome o = run(send_to(printer, serial, file, "print"));
        CHECK_FALSE(o.ok);
        CHECK(o.error.find("Look at the printer before sending again") != std::string::npos);
        CHECK(o.error.find("Nothing was sent") == std::string::npos);
        CHECK(o.result.value("start_in_doubt", false));
        CHECK(starts(printer) == 1);

        *clock = U1SendGate::IN_DOUBT_S - 1;
        CHECK_FALSE(run(send_to(printer, serial, file, "print")).ok);
        CHECK(starts(printer) == 1);
        *clock = U1SendGate::IN_DOUBT_S + 1;
        printer.change([](FakeU1Server::Setup& s) { s.start_answer = 200; s.start_prints = true; });
        CHECK(run(send_to(printer, serial, file, "print")).ok);
        CHECK(starts(printer) == 2);
    }
    SECTION("no answer, but it prints the file: that is the start")
    {
        setup.start_answer = 0;
        FakeU1Server printer(setup);
        CHECK(run(send_to(printer, serial, file, "print")).ok);
        CHECK(starts(printer) == 1);
        CHECK_FALSE(U1SendGate::held(serial));
    }
    SECTION("a plain refusal is no doubt")
    {
        setup.start_answer = 400;
        setup.start_prints = false;
        FakeU1Server  printer(setup);
        const Outcome o = run(send_to(printer, serial, file, "print"));
        CHECK_FALSE(o.ok);
        CHECK_FALSE(o.result.value("start_in_doubt", false));
        CHECK(starts(printer) == 1);
        CHECK_FALSE(U1SendGate::held(serial));
    }
    SECTION("accepted but not seen printing: the gate stays closed a while")
    {
        setup.start_prints = false;
        FakeU1Server printer(setup);
        CHECK(run(send_to(printer, serial, file, "print")).ok);
        CHECK(U1SendGate::held(serial));
    }
    *clock = 100000; // whatever is still held has run out
    CHECK_FALSE(U1SendGate::held(serial));
    U1SendGate::take(serial); // and leaves nothing behind for the next section
    U1SendGate::set_clock({});
}

TEST_CASE("U1 send by IP: what the dialog shows of a printer", "[SnapmakerLan][U1LanSend]")
{
    const ScratchFile                               file;
    const std::vector<SnapmakerLan::FileFilament>   filaments = { filament(0), filament(1) };
    SnapmakerLan::Device                            d;
    d.name = "Workshop";
    d.ip   = "127.0.0.1";

    SECTION("it answers")
    {
        FakeU1Server printer(u1("FAKE0114"));
        d.id                       = "FAKE0114";
        d.port                     = printer.port();
        const U1LanSend::Look look = U1LanSend::look_at(d, filaments, file.path.string());
        CHECK(look.refusal == "");
        CHECK(look.status.online);
        CHECK(look.heads.size() == 4);
        CHECK(look.mapping.size() == 2);
        CHECK(printer.actions().empty());
    }
    SECTION("another U1 has the address")
    {
        FakeU1Server printer(u1("FAKE9999"));
        d.id                       = "FAKE0114";
        d.port                     = printer.port();
        const U1LanSend::Look look = U1LanSend::look_at(d, filaments, file.path.string());
        CHECK(look.refusal.find("another U1") != std::string::npos);
        CHECK(look.heads.empty());
    }
    SECTION("it is switched off")
    {
        d.id = "FAKE0115";
        {
            FakeU1Server gone(u1("FAKE0115"));
            d.port = gone.port();
        }
        const U1LanSend::Look look = U1LanSend::look_at(d, filaments, file.path.string());
        CHECK(look.refusal.find("does not answer") != std::string::npos);
        CHECK(look.heads.empty());
        CHECK(look.filaments.size() == 2);
    }
}

TEST_CASE("U1 send by IP: cancelled", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server printer(u1("FAKE0106"));
    ScratchFile  file(size_t(8) << 20);
    int          asked = 0;
    SECTION("before the upload")
    {
        const Outcome o = run(send_to(printer, "FAKE0106", file, "print"), [] { return true; });
        CHECK(o.ended);
        CHECK_FALSE(o.ok);
        CHECK(o.error == "");
        CHECK(printer.actions().empty());
    }
    SECTION("during it")
    {
        const Outcome o = run(send_to(printer, "FAKE0106", file, "print"), [&asked] { return ++asked > 2; });
        CHECK_FALSE(o.ok);
        for (const std::string& a : printer.actions())
            CHECK(a.compare(0, 5, "start") != 0);
    }
}

TEST_CASE("U1 send by IP: as a job of the print-host queue", "[SnapmakerLan][U1LanSend]")
{
    FakeU1Server    printer(u1("FAKE0107"));
    ScratchFile     file;
    PrintHostUpload data;
    data.source_path = file.path;
    data.upload_path = fs::path("some folder") / "part.gcode";
    std::string error;
    int         last = -1;
    bool        saw_cancelled = false, cancel_now = false;
    auto progress = [&](Http::Progress prog, bool& cancel) {
        if (cancel) {
            saw_cancelled = true;
            return;
        }
        last   = int(prog.ulnow);
        cancel = cancel_now;
    };
    auto failed = [&](wxString text) { error = text.ToUTF8().data(); };

    SECTION("a print")
    {
        U1LanSend::Host host(send_to(printer, "FAKE0107", file, "print"));
        CHECK(host.upload(data, progress, failed, {}));
        CHECK(error == "");
        CHECK(last <= 99);
        CHECK_FALSE(host.uploaded_but_not_started());
        CHECK(printer.actions().front() == "upload part.gcode"); // never a folder
        CHECK(host.get_host() == printer.address());
        CHECK(host.records_itself());
    }
    SECTION("uploaded, not started")
    {
        printer.after_upload = [](FakeU1Server::Setup& s) { s.state = "printing"; };
        U1LanSend::Host host(send_to(printer, "FAKE0107", file, "print"));
        CHECK_FALSE(host.upload(data, progress, failed, {}));
        CHECK(error.find("the print was not started") != std::string::npos);
        CHECK(host.uploaded_but_not_started());
    }
    SECTION("cancelled is not an error")
    {
        cancel_now = true;
        U1LanSend::Host host(send_to(printer, "FAKE0107", file, "print"));
        CHECK_FALSE(host.upload(data, progress, failed, {}));
        CHECK(saw_cancelled);
        CHECK(error == "");
        CHECK(printer.actions().empty());
    }
}
