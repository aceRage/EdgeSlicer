// The Snapmaker U1's Device page (GUI/U1Page.hpp): what it reads, what may be sent and when, and that it is sent once
// and only to the printer that was added. Most of it with a printer in memory; the calls over the network with
// FakeU1Server on 127.0.0.1.

#include <catch2/catch.hpp>

#include "fake_u1_server.hpp"

#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/RemoteControl.hpp"
#include "slic3r/GUI/U1LanLink.hpp"
#include "slic3r/GUI/U1Page.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::U1Page;
using Catch::Matchers::Contains;

namespace {

const char* const JPEG = "\xFF\xD8\xFF\xE0 picture";

json objects()
{
    return json::parse(R"({"objects":["gcode","extruder","extruder1","extruder2","extruder3","heater_bed","fan","fan_generic cavity_fan",
        "led cavity_led","print_task_config","toolhead","print_stats"]})");
}

json status_json(const std::string& state)
{
    json s = json::parse(R"({
        "print_stats":{"state":"standby","filename":"","message":"","print_duration":100,"info":{"current_layer":7,"total_layer":40}},
        "display_status":{"progress":0.25},"virtual_sdcard":{"progress":0.25},
        "gcode_move":{"speed_factor":1.1},"toolhead":{"homed_axes":"xy","extruder":"extruder1"},
        "extruder":{"temperature":24.6,"target":0,"state":"PARKED"},"extruder1":{"temperature":215.2,"target":215,"state":"ACTIVATE"},
        "extruder2":{"temperature":25,"target":0},"extruder3":{"temperature":25,"target":0},
        "heater_bed":{"temperature":60,"target":60},"fan":{"speed":0.5},"fan_generic cavity_fan":{"speed":0},
        "led cavity_led":{"color_data":[[0,0,0,1]]},
        "print_task_config":{"filament_vendor":["Snapmaker","Generic","",""],"filament_type":["PLA","PETG","",""],
            "filament_sub_type":["Matte","","",""],"filament_color_rgba":["112233FF","FFFFFFFF","",""],
            "filament_exist":[true,true,false,false],"filament_edit":[false,true,true,true]}})");
    s["print_stats"]["state"] = state;
    if (state != "standby")
        s["print_stats"]["filename"] = "cube.gcode";
    return s;
}

// A printer in memory. Keeps what was asked, in order.
struct FakeLink : Link
{
    std::string              m_serial { "FAKE0001" }, answers_as { "FAKE0001" }, m_address { "http://192.0.2.7" };
    json                     status = status_json("standby"); // in braces clang makes an array of it
    std::map<std::string, Answer> answers; // what a method answers instead
    std::vector<std::string> asked;        // the methods
    std::vector<json>        params;
    std::string              bytes { JPEG };
    bool                     network { true };
    std::vector<std::pair<std::string, size_t>> pictures; // what was fetched, and how much at most
    mutable std::mutex       mutex;
    std::function<void(const std::string&)> on_ask;

    std::string id() const override { return "sm:" + m_serial; }
    std::string name() const override { return "Workshop U1"; }
    std::string serial() const override { return m_serial; }
    std::string address() const override { return m_address; }
    bool        on_network() const override { return network; }
    Answer      request(const std::string& method, const json& p, int) override
    {
        if (on_ask)
            on_ask(method);
        std::lock_guard<std::mutex> lock(mutex);
        asked.push_back(method);
        params.push_back(p);
        if (const auto it = answers.find(method); it != answers.end())
            return it->second;
        if (method == "machine.system_info")
            return Answer::good({ { "system_info", { { "product_info", { { "serial_number", answers_as } } } } } });
        if (method == "printer.objects.list")
            return Answer::good(objects());
        if (method == "server.webcams.list")
            return Answer::good({ { "webcams", json::array() } });
        if (method == "printer.objects.query")
            return Answer::good({ { "status", status } });
        if (method == "server.files.metadata")
            return Answer::good(json::parse(R"({"estimated_time":1000,"thumbnails":[{"width":300,"height":300,"relative_path":".thumbs/cube.png"}]})"));
        if (sends(method))
            return Answer::good("ok");
        return Answer::bad(Answer::Kind::NoMethod, "Method not found");
    }
    std::string picture(const std::string& path, std::string& error, size_t limit) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        pictures.emplace_back(path, limit);
        if (bytes.empty())
            error = "gone";
        return bytes;
    }

    static bool sends(const std::string& method) { return method == "printer.gcode.script" || method.rfind("printer.print.", 0) == 0; }
    // What reached the printer: the script, or the method.
    std::vector<std::string> sent() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string>    out;
        for (size_t i = 0; i < asked.size(); ++i)
            if (sends(asked[i]))
                out.push_back(asked[i] == "printer.gcode.script" ? params[i].at("script").get<std::string>() : asked[i]);
        return out;
    }
    size_t count(const std::string& method) const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return (size_t) std::count(asked.begin(), asked.end(), method);
    }
};

// The refusal's text, or "" when it was not refused.
std::string refusal_of(Session& session, const std::shared_ptr<Link>& link, const std::string& call, const json& args)
{
    try {
        session.call(link, call, args);
    } catch (const Refusal& e) {
        return e.what();
    }
    return {};
}

json yes(json args)
{
    args["confirmed"] = true;
    return args;
}

bool wait_for(const std::function<bool()>& what)
{
    for (int i = 0; i < 300; ++i) {
        if (what())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return what();
}

// The printer list with one printer in it, in a data folder of the test's own.
struct ListWith
{
    std::string             old { Slic3r::data_dir() };
    boost::filesystem::path dir { boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("u1_page_%%%%-%%%%") };
    explicit ListWith(const SnapmakerLan::Device& d)
    {
        boost::filesystem::create_directories(dir / "hub");
        Slic3r::set_data_dir(dir.string());
        SnapmakerLan::remember(d, "manual");
    }
    ~ListWith()
    {
        Slic3r::set_data_dir(old);
        boost::system::error_code ec;
        boost::filesystem::remove_all(dir, ec);
    }
};

SnapmakerLan::Device device_at(const FakeU1Server& server, const std::string& serial)
{
    SnapmakerLan::Device d;
    d.id    = serial;
    d.name  = "Workshop U1";
    d.model = "Snapmaker U1";
    d.ip    = "127.0.0.1";
    d.port  = server.port();
    return d;
}

} // namespace

TEST_CASE("U1 page: what the printer has", "[U1Page]")
{
    const Caps caps = parse_caps(objects(), json(), "http://192.0.2.7");
    REQUIRE(caps.heaters.size() == 5);
    CHECK(caps.tools == 4);
    CHECK(caps.heaters[3].id == "extruder3");
    CHECK(caps.heaters[3].label == "T4");
    CHECK(caps.heaters[3].max == 300);
    CHECK(caps.heaters[4].id == "heater_bed");
    CHECK(caps.heaters[4].max == 100);
    REQUIRE(caps.fans.size() == 2);
    CHECK(caps.fans[1].id == "fan_generic cavity_fan");
    CHECK(caps.light == "led cavity_led");
    CHECK(caps.slots);
    CHECK(caps.timelapse);
    CHECK(caps.camera == Caps::Camera::Frames);

    SECTION("nothing of a printer without the objects, and nothing that loads from it without an address") {
        const Caps none = parse_caps(json::parse(R"({"objects":["toolhead","led a b; M112","fan_generic x\ny"]})"), json(), "");
        CHECK(none.heaters.empty());
        CHECK(none.fans.empty());
        CHECK(none.light.empty());
        CHECK_FALSE(none.timelapse);
        CHECK(caps_json(none)["filaments"].empty());
    }
    SECTION("another firmware's webcam") {
        const auto camera = [](const char* cams, const char* address = "http://192.0.2.7") { return parse_caps(objects(), json::parse(cams), address); };
        CHECK(camera(R"({"webcams":[{"service":"mjpegstreamer-adaptive","stream_url":"/webcam/?action=stream"}]})").camera_url ==
              "http://192.0.2.7/webcam/?action=stream");
        CHECK(camera(R"({"webcams":[{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc"}]})").camera == Caps::Camera::Page);
        CHECK(camera(R"({"webcams":[{"service":"webrtc-camerastreamer","stream_url":"http://198.51.100.1/webcam/webrtc"}]})").camera == Caps::Camera::Frames);
        CHECK(camera(R"({"webcams":[{"enabled":false,"stream_url":"/a"}]})").camera == Caps::Camera::Frames);
        CHECK(camera(R"({"webcams":[{"stream_url":"javascript://x"}]})").camera == Caps::Camera::Frames);
        CHECK(camera(R"({"webcams":[{"stream_url":"//elsewhere/x"}]})").camera == Caps::Camera::Frames);
        CHECK(camera(R"({"webcams":[{"stream_url":"/a"}]})", "").camera == Caps::Camera::Frames);
    }
}

TEST_CASE("U1 page: what the printer shows", "[U1Page]")
{
    const Caps caps = parse_caps(objects(), json(), "http://192.0.2.7");
    MoonrakerProgress::FileMeta meta;
    meta.valid          = true;
    meta.estimated_time = 1000;
    const Reading r = parse_reading(caps, status_json("printing"), meta);
    CHECK(r.state == "printing");
    CHECK(r.file == "cube.gcode");
    CHECK(r.percent == 25);
    CHECK(r.left_s == 750);
    CHECK(r.layer == 7);
    CHECK(r.total_layers == 40);
    CHECK(r.speed == 110);
    CHECK(r.light == 1);
    CHECK(r.fans.at("fan") == 50);
    REQUIRE(r.slots.size() == 4);
    CHECK(r.slots[0].name == "T1");
    CHECK(r.slots[0].type == "PLA");
    CHECK(r.slots[0].detail == "Snapmaker Matte");
    CHECK(r.slots[0].color == "#112233");
    CHECK_FALSE(r.slots[0].edit);
    CHECK(r.slots[1].active);
    CHECK(r.slots[1].held);
    CHECK(r.slots[1].edit);
    CHECK_FALSE(r.slots[2].loaded);

    const json page = reading_json(caps, r);
    CHECK(page["left_text"] == "0h13m");
    CHECK(page["heaters"].size() == 5);
    CHECK(page["light"] == true);

    CHECK(parse_reading(caps, status_json("complete"), meta).percent == 100);
    CHECK_FALSE(parse_reading(caps, status_json("paused"), meta).moving());
    CHECK(reading_json(caps, parse_reading(caps, status_json("standby"), meta))["percent"].is_null());
    // Half an answer, or a wrong one, is shown as far as it goes.
    const Reading odd = parse_reading(caps, json::parse(R"({"print_stats":{"state":5},"extruder":"x","fan":{"speed":"a"},"toolhead":[]})"), meta);
    CHECK(odd.state == "idle");
    CHECK(odd.heaters.empty());
    CHECK_FALSE(odd.homed_known);
    CHECK(time_left(90000) == "1d1h0m");
    CHECK(time_left(0).empty());
}

TEST_CASE("U1 page: each command as the printer gets it", "[U1Page]")
{
    struct Case { const char* args; const char* state; const char* sent; };
    const std::vector<Case> cases = {
        { R"({"action":"pause"})", "printing", "printer.print.pause" },
        { R"({"action":"resume"})", "paused", "printer.print.resume" },
        { R"({"action":"stop"})", "paused", "printer.print.cancel" },
        { R"({"action":"temperature","heater":"extruder2","target":215})", "printing", "SET_HEATER_TEMPERATURE HEATER=extruder2 TARGET=215" },
        { R"({"action":"temperature","heater":"heater_bed","target":400})", "standby", "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=100" },
        { R"({"action":"temperature","heater":"heater_bed","target":5})", "standby", "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=20" },
        { R"({"action":"temperature","heater":"heater_bed","target":0})", "standby", "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=0" },
        { R"({"action":"fan","fan":"fan","percent":50})", "printing", "M106 S128" },
        { R"({"action":"fan","fan":"fan_generic cavity_fan","percent":5})", "standby", "SET_FAN_SPEED FAN=cavity_fan SPEED=0.05" },
        { R"({"action":"fan","fan":"fan_generic cavity_fan","percent":300})", "standby", "SET_FAN_SPEED FAN=cavity_fan SPEED=1.00" },
        { R"({"action":"speed","value":10})", "printing", "M220 S50" },
        { R"({"action":"light","on":false})", "standby", "SET_LED LED=cavity_led WHITE=0" },
        { R"({"action":"jog","axis":"x","mm":-0.1})", "standby", "G91\nG1 X-0.1 F3600\nG90" },
        { R"({"action":"jog","axis":"z","mm":10})", "paused", "G91\nG1 Z10 F1800\nG90" },
        { R"({"action":"home"})", "standby", "G28" },
        { R"({"action":"home","axes":"xy"})", "standby", "G28 X Y" },
        { R"({"action":"tool","index":2})", "standby", "T2 A0" },
        { R"({"action":"tool","index":0,"park":true})", "standby", "PARK_EXTRUDER" },
        { R"({"action":"tool","index":3,"park":true})", "standby", "PARK_EXTRUDER3" },
        { R"({"action":"extrude","mm":-10})", "standby", "M83\nG1 E-10 F300" },
        { R"({"action":"filament","index":1,"vendor":"Snapmaker","type":"PLA","sub":"Silk","color":"#a1b2c3"})", "standby",
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER='1' FILAMENT_TYPE='PLA' FILAMENT_SUBTYPE='Silk' FILAMENT_COLOR_RGBA='A1B2C3FF' SAVE='1' VENDOR='Snapmaker'" },
    };
    for (const Case& c : cases) {
        DYNAMIC_SECTION(c.args << " while " << c.state) {
            auto link    = std::make_shared<FakeLink>();
            link->status = status_json(c.state);
            Session session;
            // Asked about first: nothing is sent.
            const json ask = session.call(link, "command", json::parse(c.args));
            CHECK_FALSE(ask["confirm"]["title"].get<std::string>().empty());
            CHECK_FALSE(ask["confirm"]["lines"].empty());
            CHECK(link->sent().empty());
            CHECK(session.call(link, "command", yes(json::parse(c.args))).contains("sent"));
            CHECK(link->sent() == std::vector<std::string> { c.sent });
            // Who it is was asked directly before.
            REQUIRE(link->asked.size() >= 2);
            CHECK(link->asked[link->asked.size() - 2] == "machine.system_info");
        }
    }
}

TEST_CASE("U1 page: what is refused never reaches the printer", "[U1Page]")
{
    struct Case { const char* args; const char* state; const char* why; };
    const std::vector<Case> cases = {
        { R"({"action":"jog","axis":"x","mm":1})", "printing", "cannot be moved now" },
        { R"({"action":"home"})", "printing", "cannot be moved now" },
        { R"({"action":"extrude","mm":10})", "printing", "cannot be moved now" },
        { R"({"action":"tool","index":1})", "printing", "cannot be changed now" },
        { R"({"action":"tool","index":1})", "paused", "cannot be changed now" },
        { R"({"action":"filament","index":1,"vendor":"Generic","type":"PLA","sub":"","color":"#FFFFFF"})", "paused", "cannot be changed now" },
        { R"({"action":"filament","index":0,"vendor":"Generic","type":"PLA","sub":"","color":"#FFFFFF"})", "standby", "read this spool itself" },
        { R"({"action":"filament","index":2,"vendor":"Generic","type":"PLA","sub":"","color":"#FFFFFF"})", "standby", "not loaded" },
        { R"({"action":"filament","index":1,"vendor":"Generic","type":"PLA' X='","sub":"","color":"#FFFFFF"})", "standby", "does not know this filament" },
        { R"({"action":"filament","index":1,"vendor":"Generic","type":"PLA","sub":"","color":"#FFFF'F"})", "standby", "does not know this filament" },
        { R"({"action":"pause"})", "standby", "nothing to pause" },
        { R"({"action":"pause"})", "paused", "nothing to pause" },
        { R"({"action":"resume"})", "printing", "no paused print" },
        { R"({"action":"stop"})", "complete", "nothing to stop" },
        { R"({"action":"jog","axis":"x","mm":55})", "standby", "cannot do that" },
        { R"({"action":"jog","axis":"e","mm":1})", "standby", "cannot do that" },
        { R"({"action":"extrude","mm":500})", "standby", "cannot do that" },
        { R"({"action":"tool","index":4})", "standby", "cannot do that" },
        { R"({"action":"tool","index":-1})", "standby", "cannot do that" },
        { R"({"action":"temperature","heater":"extruder9","target":200})", "standby", "cannot do that" },
        { R"({"action":"temperature","heater":"heater_bed","target":-5})", "standby", "below 0" },
        { R"({"action":"temperature","heater":"heater_bed","target":"60"})", "standby", "cannot do that" },
        { R"({"action":"fan","fan":"fan_generic x","percent":5})", "standby", "cannot do that" },
        { R"({"action":"light","on":"yes"})", "standby", "cannot do that" },
        { R"({"action":"script","script":"M112"})", "standby", "cannot do that" },
        { R"({})", "standby", "cannot do that" },
    };
    for (const Case& c : cases) {
        DYNAMIC_SECTION(c.args << " while " << c.state) {
            auto link    = std::make_shared<FakeLink>();
            link->status = status_json(c.state);
            Session session;
            CHECK_THAT(refusal_of(session, link, "command", json::parse(c.args)), Contains(c.why));
            CHECK_THAT(refusal_of(session, link, "command", yes(json::parse(c.args))), Contains(c.why));
            CHECK(link->sent().empty());
        }
    }
}

TEST_CASE("U1 page: only to the printer that was added, and once", "[U1Page]")
{
    auto       link = std::make_shared<FakeLink>();
    Session    session;
    const json home = { { "action", "home" } };

    SECTION("another printer at its address") {
        link->answers_as = "FAKE0002";
        CHECK_THAT(refusal_of(session, link, "command", home), Contains("Another printer"));
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("Another printer"));
        const json read = session.call(link, "read", json::object());
        CHECK(read["online"] == false);
        CHECK(read["reading"].is_null());
    }
    SECTION("another printer took the address after it was read and asked about") {
        CHECK(session.call(link, "read", json::object())["online"] == true);
        session.call(link, "command", home);
        link->answers_as = "FAKE0002";
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("Another printer"));
    }
    SECTION("a printer that does not say who it is, or whose serial number is not known") {
        link->answers["machine.system_info"] = Answer::good(json::object());
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("serial number is not known"));
        link->answers["machine.system_info"] = Answer::bad(Answer::Kind::Refused, "Unauthorized");
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("Unauthorized"));
        link->answers.clear();
        link->m_serial.clear();
        link->answers_as.clear();
        CHECK_FALSE(refusal_of(session, link, "command", yes(home)).empty());
    }
    SECTION("offline") {
        link->answers["printer.objects.query"] = Answer::bad(Answer::Kind::Silent, "");
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("does not answer"));
        const json read = session.call(link, "read", json::object());
        CHECK(read["online"] == false);
        CHECK(read["said"] == "Offline");
    }
    SECTION("without a reading of its state") {
        link->status.erase("print_stats");
        CHECK_FALSE(refusal_of(session, link, "command", yes(home)).empty());
    }
    CHECK(link->sent().empty());

    SECTION("no answer after it was sent: not sent again, and not called failed") {
        link->answers["printer.gcode.script"] = Answer::bad(Answer::Kind::Silent, "");
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("may still run"));
        CHECK(link->sent().size() == 1);
    }
    SECTION("refused by the printer: once as well") {
        link->answers["printer.gcode.script"] = Answer::bad(Answer::Kind::Refused, "Must home axis first");
        CHECK_THAT(refusal_of(session, link, "command", yes(home)), Contains("Must home axis first"));
        CHECK(link->sent().size() == 1);
    }
    SECTION("a second press while the first is on its way; Stop does not wait") {
        std::string second = "-", stop = "-";
        link->status   = status_json("paused");
        bool nested    = false;
        link->on_ask   = [&](const std::string& method) {
            if (nested || method != "printer.gcode.script")
                return;
            nested = true;
            second = refusal_of(session, link, "command", yes(home));
            stop   = refusal_of(session, link, "command", yes({ { "action", "stop" } }));
        };
        session.call(link, "command", yes(home));
        CHECK_THAT(second, Contains("still busy"));
        CHECK(stop.empty());
        CHECK(link->sent() == std::vector<std::string> { "printer.print.cancel", "G28" });
    }
}

TEST_CASE("U1 page: what a question says", "[U1Page]")
{
    auto       link = std::make_shared<FakeLink>();
    Session    session;
    const auto ask  = [&](const json& args) { return session.call(link, "command", args)["confirm"]; };
    // Z is not homed in this reading, X is.
    CHECK(ask({ { "action", "jog" }, { "axis", "z" }, { "mm", 1 } })["lines"].size() == 3);
    CHECK(ask({ { "action", "jog" }, { "axis", "x" }, { "mm", 1 } })["lines"].size() == 2);
    // The toolhead in use is hot; then it is cold.
    CHECK_THAT(ask({ { "action", "extrude" }, { "mm", 10 } })["lines"][0].get<std::string>(), Contains("T2: "));
    link->status["extruder1"]["temperature"] = 30;
    CHECK(ask({ { "action", "extrude" }, { "mm", 10 } })["ok"] == "Still load");
    CHECK(link->sent().empty());
}

TEST_CASE("U1 page: files, plate picture and time-lapses", "[U1Page]")
{
    auto    link = std::make_shared<FakeLink>();
    Session session;
    json    list = json::array();
    for (int i = 0; i < 40; ++i)
        list.push_back({ { "path", "f" + std::to_string(i) + ".gcode" }, { "size", 10 }, { "modified", 1000 + i } });
    link->answers["server.files.list"] = Answer::good(list);
    const json files                   = session.call(link, "files", json::object())["files"];
    REQUIRE(files.size() == 30);
    CHECK(files[0]["name"] == "f39.gcode");

    CHECK_THAT(session.call(link, "plate", { { "file", "cube.gcode" } })["picture"].get<std::string>(), Contains("data:image/jpeg;base64,"));
    link->bytes = "<html>";
    CHECK(session.call(link, "plate", { { "file", "cube.gcode" } })["picture"].is_null());
    CHECK(session.call(link, "plate", { { "file", "../x" } })["picture"].is_null());

    CHECK_THAT(refusal_of(session, link, "films", json::object()), Contains("does not offer its time-lapses"));
    link->answers["camera.get_timelapse_instance"] = Answer::good(json::parse(R"({"state":"success","total_count":3,"instances":[
        {"gcode_name":"old","video_local_url_suffix":"/files/camera/a b.mp4","unix_timestamp_s":10,"thumbnail_base64":"/9j/AAAA"},
        {"gcode_name":"","video_local_url_suffix":"/files/camera/new.mp4","unix_timestamp_s":20,"thumbnail_base64":"\"><script>"},
        {"gcode_name":"bad","video_local_url_suffix":"/files/../../etc/x"}]})"));
    const json films = session.call(link, "films", json::object())["files"];
    REQUIRE(films.size() == 2);
    CHECK(films[0]["name"] == "new.mp4");
    CHECK(films[0]["picture"].is_null());
    CHECK(films[1]["url"] == "http://192.0.2.7/server/files/camera/a%20b.mp4");
    CHECK(films[1]["picture"] == "data:image/jpeg;base64,/9j/AAAA");
    link->m_address.clear();
    CHECK_FALSE(refusal_of(session, link, "films", json::object()).empty());
}

TEST_CASE("U1 page: the camera is stopped when nobody looks", "[U1Page]")
{
    using std::chrono::milliseconds;
    auto            link = std::make_shared<FakeLink>();
    Monitors::Times times;
    times.unseen = milliseconds(300);
    Session    session(times);
    const json start = { { "action", "start" } }, frame = { { "action", "frame" } };
    CHECK_THAT(refusal_of(session, link, "camera", start), Contains("does not offer its camera"));
    link->answers["camera.stop_monitor"]  = Answer::good(json::object());
    link->answers["camera.start_monitor"] = Answer::good({ { "state", "success" }, { "url", "/files/camera/monitor.jpg.enc" } });
    CHECK_FALSE(refusal_of(session, link, "camera", start).empty());
    CHECK(link->count("camera.stop_monitor") == 1); // started, but not to be shown
    link->answers["camera.start_monitor"] = Answer::good({ { "state", "success" }, { "url", "/files/camera/monitor.jpg" } });

    SECTION("pictures, each once") {
        session.call(link, "camera", start);
        CHECK(session.call(link, "camera", frame)["seq"] == 1);
        CHECK(session.call(link, "camera", frame)["picture"].is_null());
        {
            std::lock_guard<std::mutex> lock(link->mutex);
            link->bytes = std::string(JPEG) + "2";
        }
        CHECK(session.call(link, "camera", frame)["seq"] == 2);
        session.call(link, "camera", { { "action", "stop" } });
        CHECK(link->count("camera.stop_monitor") == 2);
        CHECK_FALSE(refusal_of(session, link, "camera", frame).empty());
    }
    SECTION("unseen") {
        session.call(link, "camera", start);
        CHECK(wait_for([&] { return link->count("camera.stop_monitor") == 2; }));
        CHECK(session.monitors().running() == 0);
    }
    SECTION("the app's end") {
        session.call(link, "camera", start);
        session.stop_all();
        CHECK(link->count("camera.stop_monitor") == 2);
        CHECK(session.monitors().running() == 0);
    }
}

TEST_CASE("U1 page: the page's messages and words", "[U1Page]")
{
    Ask ask;
    REQUIRE(parse_message(R"(u1_call:{"n":"a-1","id":"sm:FAKE0001","call":"read","args":{"refresh":true}})", ask));
    CHECK(ask.id == "sm:FAKE0001");
    CHECK(ask.args["refresh"] == true);
    for (const char* bad : { "u1_call:", "u1_call:[]", "u1_call:{", R"(u1_call:{"n":"a","call":"read"})", R"(u1_call:{"n":"a\"b","id":"x","call":"read"})",
                             R"(printers_get:{"n":"a","id":"x","call":"read"})" })
        CHECK_FALSE(parse_message(bad, ask));
    CHECK_FALSE(parse_message("u1_call:" + std::string(9000, ' ') + R"({"n":"a","id":"x","call":"read"})", ask));

    Session session;
    CHECK(session.call(nullptr, "texts", json::object()).contains("Printing Task"));
    CHECK_FALSE(refusal_of(session, nullptr, "read", json::object()).empty());
    CHECK_FALSE(refusal_of(session, std::make_shared<FakeLink>(), "elsewhere", json::object()).empty());
}

TEST_CASE("U1 page: the pictures of the file list", "[U1Page]")
{
    Session session;
    auto    link = std::make_shared<FakeLink>();
    link->answers["server.files.metadata"] = Answer::good(json::parse(R"({"thumbnails":[
        {"width":32,"height":32,"relative_path":".thumbs/a-32.png"},{"width":96,"height":96,"relative_path":".thumbs/a-96.png"},
        {"width":300,"height":300,"relative_path":".thumbs/a-300.png"}]})"));
    const auto thumb = [&](const std::string& file, int width) { return session.call(link, "thumb", { { "file", file }, { "width", width } })["picture"]; };

    // The smallest that is large enough, never the G-code itself.
    CHECK_THAT(thumb("dir/a b.gcode", 40).get<std::string>(), Contains("data:image/jpeg;base64,"));
    thumb("dir/a b.gcode", 20);
    thumb("dir/a b.gcode", 5000);
    REQUIRE(link->pictures.size() == 3);
    CHECK(link->pictures[0].first == "server/files/gcodes/dir/.thumbs/a-96.png");
    CHECK(link->pictures[1].first == "server/files/gcodes/dir/.thumbs/a-32.png");
    CHECK(link->pictures[2].first == "server/files/gcodes/dir/.thumbs/a-300.png");
    CHECK(link->pictures[0].second <= 1024 * 1024);

    link->bytes = "<svg onload=\"x\">";
    CHECK(thumb("a.gcode", 40).is_null());
    link->bytes = std::string(JPEG) + std::string(1024 * 1024, 'x');
    CHECK(thumb("a.gcode", 40).is_null());
    CHECK(thumb("../a.gcode", 40).is_null());
    link->bytes = JPEG;
    link->answers["server.files.metadata"] = Answer::good(json::object());
    CHECK(thumb("a.gcode", 40).is_null());
    CHECK(link->pictures.size() == 5);

    // Not known is not "has none": the page asks again another time.
    link->answers["server.files.metadata"] = Answer::bad(Answer::Kind::Silent, "");
    CHECK_FALSE(refusal_of(session, link, "thumb", { { "file", "a.gcode" }, { "width", 40 } }).empty());
}

TEST_CASE("U1 page: what is left away from the printer's network", "[U1Page]")
{
    Session session;
    auto    link     = std::make_shared<FakeLink>();
    link->network    = false;
    link->m_address  = "";
    link->answers_as = "fake0001"; // spelled another way, and still the one that was asked
    const json read  = session.call(link, "read", json::object());
    REQUIRE(read["online"] == true);
    CHECK(read["way"] == "account");
    CHECK(read["caps"]["network"] == false);
    CHECK(read["caps"]["timelapse"] == false);
    CHECK(read["caps"]["tools"] == 4);
    CHECK(link->count("server.webcams.list") == 0);
    for (const char* call : { "files", "films" })
        CHECK_THAT(refusal_of(session, link, call, json::object()), Contains("on your network"));
    CHECK_THAT(refusal_of(session, link, "camera", { { "action", "start" } }), Contains("on your network"));
    CHECK(session.call(link, "plate", { { "file", "cube.gcode" } })["picture"].is_null());
    CHECK(link->pictures.empty());
    CHECK(link->count("server.files.list") == 0);

    link->status = status_json("printing");
    session.call(link, "command", yes({ { "action", "pause" } }));
    CHECK(link->sent() == std::vector<std::string> { "printer.print.pause" });

    SECTION("one that does not say its serial number is the one that was asked")
    {
        link->answers["machine.system_info"] = Answer::bad(Answer::Kind::Refused, "no");
        CHECK(session.call(link, "read", { { "refresh", true } })["online"] == true);
    }
    SECTION("one that names another is not")
    {
        link->answers_as = "FAKE0002";
        CHECK_THAT(refusal_of(session, link, "command", yes({ { "action", "stop" } })), Contains("Another printer"));
        CHECK(link->sent().size() == 1);
    }
    SECTION("nothing left this computer")
    {
        link->answers["printer.print.cancel"] = Answer::bad(Answer::Kind::Unsent, "signed out");
        const std::string why = refusal_of(session, link, "command", yes({ { "action", "stop" } }));
        CHECK_THAT(why, Contains("was not sent"));
        CHECK_THAT(why, Contains("signed out"));
        CHECK_THAT(why, !Contains("may still run"));
    }
}

TEST_CASE("U1 page: a U1 on the network", "[U1Page]")
{
    FakeU1Server server;
    Session      session;
    auto         link = std::make_shared<U1LanLink>(device_at(server, "FAKE0001"));
    CHECK(link->id() == "sm:FAKE0001");

    const json read = session.call(link, "read", json::object());
    CHECK(read["error"] == "");
    REQUIRE(read["online"] == true);
    CHECK(read["caps"]["tools"] == 4);
    CHECK(read["reading"]["heaters"].size() == 4); // the fake one says nothing about its bed
    CHECK(session.call(link, "files", json::object())["files"][0]["name"] == "plate one.gcode");

    session.call(link, "command", { { "action", "home" } });
    CHECK(server.actions().empty());
    session.call(link, "command", yes({ { "action", "home" } }));
    CHECK(server.actions() == std::vector<std::string> { "script G28" });

    // A proxy that gave up waiting after the command had run.
    server.change([](FakeU1Server::Setup& s) { s.state = "printing"; s.broken = 504; });
    CHECK_THAT(refusal_of(session, link, "command", yes({ { "action", "pause" } })), Contains("may still run"));
    CHECK(server.actions().size() == 2);

    server.change([](FakeU1Server::Setup& s) { s.serial = "FAKE0002"; });
    CHECK_THAT(refusal_of(session, link, "command", yes({ { "action", "stop" } })), Contains("Another printer"));
    CHECK(server.actions().size() == 2);

    // The camera's calls go over the websocket.
    CHECK(link->request("camera.start_monitor", json::object(), 5).kind == Answer::Kind::NoMethod);
    server.change([](FakeU1Server::Setup& s) { s.socket = { { "camera.start_monitor", { { "state", "success" } } } }; });
    const Answer a = link->request("camera.start_monitor", json::object(), 5);
    REQUIRE(a.ok());
    CHECK(a.result["state"] == "success");
    CHECK(server.calls().size() == 2);
}

TEST_CASE("U1 page: nobody at the address", "[U1Page]")
{
    SnapmakerLan::Device d;
    {
        FakeU1Server gone;
        d = device_at(gone, "FAKE0001");
    }
    U1LanLink link(d);
    CHECK(link.request("printer.info", json::object(), 3).kind == Answer::Kind::Silent);
    CHECK(link.request("camera.start_monitor", json::object(), 3).kind == Answer::Kind::Silent);
    std::string error;
    CHECK(link.picture("server/files/camera/monitor.jpg", error).empty());
    CHECK_FALSE(error.empty());
}

TEST_CASE("The phone's and the Printers tab's commands go only to the LAN Snapmaker they are for", "[U1Page][RemoteControl]")
{
    FakeU1Server server;
    ListWith     list(device_at(server, "FAKE0001"));
    const auto   pause = [&server](const std::string& base = std::string()) {
        auto p          = std::make_shared<RemoteControl::Prepared>();
        p->kind         = "snapmaker";
        p->action       = "pause";
        p->printer_id   = "sm:FAKE0001";
        p->printer_name = "Workshop U1";
        p->url          = (base.empty() ? "http://" + server.address() : base) + "/printer/print/pause";
        bool        ok  = false;
        std::string error;
        RemoteControl::Sink sink;
        sink.progress = [](int, const std::string&) {};
        sink.done     = [&](bool done, const std::string& why, const json&) { ok = done; error = why; };
        RemoteControl::run(p, sink);
        return std::make_pair(ok, error);
    };
    CHECK(pause().first);
    CHECK(server.actions() == std::vector<std::string> { "pause" });
    server.change([](FakeU1Server::Setup& s) { s.serial = "FAKE0002"; });
    const auto other = pause();
    CHECK_FALSE(other.first);
    CHECK_THAT(other.second, Contains("Another printer"));
    CHECK_FALSE(pause("http://192.0.2.9").first); // composed for an address it no longer has
    CHECK(server.actions().size() == 1);
    // One that gives no serial number is taken at its address.
    server.change([](FakeU1Server::Setup& s) { s.serial.clear(); });
    CHECK(pause().first);
    CHECK(server.actions().size() == 2);
}
