#include <catch2/catch.hpp>

#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/Utils/WorkListAdd.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "slic3r/Utils/WorkListStore.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <deque>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using json   = nlohmann::json;
namespace fs = boost::filesystem;
namespace WLA = Slic3r::WorkListAdd;

// Work List PR 4 (design tests/design_work_list_queue.md, section 7.2 item 1 and 2): a job made
// from a send dialog or the plate menu, the file it queues, the rev retry, and the G-code archive
// sidecar's nozzle diameters. Temp directories only; no hub, no printer.

namespace {

constexpr WorkList::Time NOW = 1800000000;

struct TempDir
{
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / fs::unique_path("worklist-add-test-%%%%-%%%%-%%%%")) { fs::create_directories(path); }
    ~TempDir()
    {
        boost::system::error_code ec;
        fs::remove_all(path, ec);
    }
    std::string write(const std::string& name, const std::string& data) const
    {
        const fs::path p = path / name;
        boost::nowide::ofstream f(p.string(), std::ios::binary);
        f << data;
        return p.string();
    }
};

WLA::PlateJob u1_plate()
{
    WLA::PlateJob p;
    p.plate_index      = 1;
    p.plate_name       = "Brackets";
    p.project_title    = "Shelf";
    p.printer_model    = "Snapmaker U1";
    p.nozzles          = { 0.4, 0.4, 0.4, 0.4 };
    p.bed_type         = "textured_plate";
    p.filaments        = { { 0, "PLA", "#FF0000", 12.5 }, { 2, "PETG", "#000000", 3.0, 1 } };
    p.estimated_time_s = 3725;
    p.input_hash       = "abc123";
    return p;
}

json u1_row(const std::string& id)
{
    return json{ { "id", id },          { "kind", "snapmaker" }, { "model", "Snapmaker U1" }, { "online", true }, { "watched", true },
                 { "status", "standby" }, { "status_at", NOW - 2 }, { "task", "last.gcode" } };
}

// A fake hub for post_job: answers in order, and records what was asked.
struct FakeHub
{
    std::deque<std::pair<int, std::string>> answers;
    std::vector<std::string>                asked;
    WLA::Call call()
    {
        return [this](const std::string& method, const std::string& sub, const std::string& body) {
            asked.push_back(method + " " + sub + (method == "POST" ? " rev=" + std::to_string(json::parse(body).value("rev", -1LL)) : ""));
            if (answers.empty()) return std::make_pair(503, std::string());
            auto a = answers.front();
            answers.pop_front();
            return a;
        };
    }
};

} // namespace

TEST_CASE("work list add: the queued file's name", "[WorkList]")
{
    CHECK(WLA::payload_name("Shelf_Brackets.gcode", 1, false) == "Shelf_Brackets.gcode");
    CHECK(WLA::payload_name("Shelf_Brackets", 1, false) == "Shelf_Brackets.gcode");
    // The format decides the extension, whatever the dialog's name ends in.
    CHECK(WLA::payload_name("Shelf.gcode", 0, true) == "Shelf.gcode.3mf");
    CHECK(WLA::payload_name("Shelf.3mf", 0, true) == "Shelf.gcode.3mf");
    CHECK(WLA::payload_name("Shelf.GCODE.3MF", 0, false) == "Shelf.gcode");
    // Folders and characters a file name cannot hold go.
    CHECK(WLA::payload_name("prints/sub/Shelf.gcode", 0, false) == "Shelf.gcode");
    CHECK(WLA::payload_name("C:\\prints\\Shelf.gcode", 0, false) == "Shelf.gcode");
    CHECK(WLA::payload_name("a<b>c:d\"e|f?g*h.gcode", 0, false) == "abcdefgh.gcode");
    // Nothing usable: the plate's number.
    CHECK(WLA::payload_name("", 2, false) == "plate_3.gcode");
    CHECK(WLA::payload_name("  ..  ", 0, true) == "plate_1.gcode.3mf");
    CHECK(WLA::payload_name(".gcode", 0, false) == "plate_1.gcode");
    CHECK(WLA::payload_name(std::string(300, 'x'), 0, false).size() == 120 + 6);
}

TEST_CASE("work list add: the mapping is kept in a form the store keeps", "[WorkList]")
{
    CHECK(WLA::mapping_json("ams", "") == json("auto"));
    CHECK(WLA::mapping_json("slots", "   ") == json("auto"));
    const json m = WLA::mapping_json("ams", "0:0-2,1:128-0");
    REQUIRE(m.is_object());
    CHECK(m["kind"] == "ams");
    CHECK(m["wire"] == "0:0-2,1:128-0");
    CHECK(WLA::mapping_json("", "0:1")["kind"] == "slots");
}

TEST_CASE("work list add: the job a send dialog makes", "[WorkList]")
{
    WLA::Choice c;
    c.options      = json{ { "bed_leveling", true }, { "timelapse", false } };
    c.mapping_kind = "ams";

    SECTION("a Bambu printer is the target")
    {
        c.printer_id   = "01P00A123456789";
        c.mapping_wire = "0:0-2";
        const WLA::Plan p = WLA::plan(u1_plate(), c);
        REQUIRE(p.status == 200);
        CHECK_FALSE(p.to_pool);
        CHECK(p.note.empty());
        CHECK(p.job["target"] == json{ { "printer", "01P00A123456789" } });
        CHECK(p.job["mapping"]["wire"] == "0:0-2");
        CHECK(p.job["options"]["bed_leveling"] == true);
        CHECK(p.job["start"] == "manual"); // D5: never auto from an add
        CHECK(p.job["plate_number"] == 2);
        CHECK(p.job["title"] == "Brackets");
        CHECK(p.job["input_hash"] == "abc123");
        CHECK(p.job["sliced_for"]["printer_model"] == "Snapmaker U1");
        CHECK(p.job["sliced_for"]["nozzles"].size() == 4);
        CHECK(p.job["sliced_for"]["bed_type"] == "textured_plate");
        CHECK(p.job["filaments"].size() == 2);
        CHECK(p.job["filaments"][1]["index"] == 2);
        CHECK(p.job["filaments"][1]["tool"] == 1); // moved to another tool
        CHECK_FALSE(p.job["filaments"][0].contains("tool"));
        CHECK(p.job["estimated_time_s"] == 3725);
        CHECK(WLA::where_text(p, "Office X1C") == "Office X1C");
        CHECK(WLA::where_text(p, "") == "01P00A123456789");
    }
    SECTION("a saved device and a LAN Snapmaker are targets")
    {
        c.printer_id = "ph:dev-1";
        CHECK(WLA::plan(u1_plate(), c).job["target"]["printer"] == "ph:dev-1");
        c.printer_id = "sm:U1-0001";
        CHECK(WLA::plan(u1_plate(), c).job["target"]["printer"] == "sm:U1-0001");
    }
    SECTION("the preset's own host and connect go to the model's pool, and say so (D21)")
    {
        for (const char* id : { "host", "connect" }) {
            c.printer_id      = id;
            const WLA::Plan p = WLA::plan(u1_plate(), c);
            REQUIRE(p.status == 200);
            CHECK(p.to_pool);
            CHECK(p.job["target"] == json{ { "model", "Snapmaker U1" } });
            CHECK(p.note.find("Any Snapmaker U1") != std::string::npos);
            CHECK(WLA::where_text(p, "whatever") == "Any Snapmaker U1");
        }
    }
    SECTION("no printer (the plate menu): the pool, without a note")
    {
        c.printer_id      = "";
        const WLA::Plan p = WLA::plan(u1_plate(), c);
        CHECK(p.to_pool);
        CHECK(p.note.empty());
        CHECK(WLA::mapping_json(c.mapping_kind, c.mapping_wire) == json("auto"));
    }
    SECTION("no model: only a named printer will do")
    {
        WLA::PlateJob plate = u1_plate();
        plate.printer_model = "  ";
        c.printer_id        = "";
        WLA::Plan p         = WLA::plan(plate, c);
        CHECK(p.status == 400);
        CHECK_FALSE(p.error.empty());
        c.printer_id = "sm:U1-0001";
        p            = WLA::plan(plate, c);
        CHECK(p.status == 200);
        CHECK(p.job["sliced_for"]["printer_model"] == "");
    }
    SECTION("titles and odd numbers")
    {
        WLA::PlateJob plate = u1_plate();
        plate.plate_name    = "";
        CHECK(WLA::plan(plate, c).job["title"] == "Shelf");
        plate.project_title = "";
        CHECK(WLA::plan(plate, c).job["title"] == "Plate 2");
        plate.nozzles          = { 0.4, -1.0, 0.0 };
        plate.estimated_time_s = -5;
        const WLA::Plan p      = WLA::plan(plate, c);
        CHECK(p.job["sliced_for"]["nozzles"] == json::array({ 0.4 }));
        CHECK(p.job["estimated_time_s"] == 0);
    }
}

TEST_CASE("work list add: a job from a send is what the hub's store keeps", "[WorkList]")
{
    TempDir                t;
    const std::string      file  = t.write("Shelf_Brackets.gcode", "; printer_model = Snapmaker U1\nG28\n");
    const std::string      thumb = t.write("thumbnail.png", std::string("\x89PNG\r\n\x1a\n", 8) + "0000");
    WorkList::Store        s((t.path / "worklist").string());
    s.load(NOW);

    WLA::Choice c;
    c.printer_id   = "sm:U1-0001";
    c.options      = json{ { "unload_at_end", true } };
    c.mapping_kind = "slots";
    c.mapping_wire = "0:1,2:3";
    const WLA::Plan plan = WLA::plan(u1_plate(), c);
    const json      body = WLA::body(plan, file, thumb, 0);
    CHECK(body["thumbnail"] == thumb);
    const WorkList::Reply r = s.add(body, u1_row("sm:U1-0001"), "desktop", NOW);
    REQUIRE(r.status == 200);
    const WorkList::Job j = s.snapshot().jobs.at(0);
    CHECK(j.target_printer == "sm:U1-0001");
    CHECK(j.model == "Snapmaker U1");
    CHECK(j.nozzles == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
    CHECK(j.bed_type == "textured_plate");
    CHECK(j.payload_name == "Shelf_Brackets.gcode");
    CHECK(j.has_thumbnail);
    CHECK(j.mapping.is_object());
    CHECK(j.mapping["wire"] == "0:1,2:3");
    CHECK(j.options["unload_at_end"] == true);
    CHECK(j.input_hash == "abc123");
    CHECK_FALSE(j.auto_start);
    CHECK(j.plate_number == 2);
    REQUIRE(j.filaments.size() == 2);
    CHECK(j.filaments[0].tool == -1);
    CHECK(j.filaments[0].gcode_tool() == 0);
    CHECK(j.filaments[1].tool == 1);
    CHECK(j.filaments[1].gcode_tool() == 1);
    CHECK(WorkList::job_to_json(j)["filaments"][1]["tool"] == 1);

    // The plate menu's add: no printer, the pool of the model, no thumbnail.
    c.printer_id = "";
    const WorkList::Reply pool = s.add(WLA::body(WLA::plan(u1_plate(), c), file, "", 1), json(), "desktop", NOW);
    REQUIRE(pool.status == 200);
    CHECK(s.snapshot().jobs.at(1).target_model == "Snapmaker U1");
    CHECK(s.snapshot().jobs.at(1).target_printer.empty());

    // A plate sliced for another model is refused for this printer by the store, not here.
    WLA::PlateJob other = u1_plate();
    other.printer_model = "Bambu Lab H2D";
    c.printer_id        = "sm:U1-0001";
    CHECK(s.add(WLA::body(WLA::plan(other, c), file, "", 2), u1_row("sm:U1-0001"), "desktop", NOW).status == 409);
}

TEST_CASE("work list add: the rev is read first and a stale one is retried once", "[WorkList]")
{
    FakeHub hub;
    auto    make = [](long long rev) { return json{ { "rev", rev } }; };

    SECTION("plain add")
    {
        hub.answers   = { { 200, R"({"rev":4,"jobs":[]})" }, { 200, R"({"ok":true,"id":"j1","rev":5})" } };
        long long rev = -1;
        const auto r  = WLA::post_job(hub.call(), make, rev);
        CHECK(r.first == 200);
        CHECK(rev == 5);
        CHECK(hub.asked == std::vector<std::string>{ "GET ", "POST /jobs rev=4" });
    }
    SECTION("a stale rev: read again, once more")
    {
        hub.answers   = { { 200, R"({"rev":4})" }, { 409, R"({"code":"stale","rev":6})" }, { 200, R"({"rev":6})" }, { 200, R"({"ok":true,"rev":7})" } };
        long long rev = -1;
        CHECK(WLA::post_job(hub.call(), make, rev).first == 200);
        CHECK(rev == 7);
        CHECK(hub.asked == std::vector<std::string>{ "GET ", "POST /jobs rev=4", "GET ", "POST /jobs rev=6" });
    }
    SECTION("stale twice: no third try")
    {
        hub.answers   = { { 200, R"({"rev":4})" }, { 409, R"({"code":"stale"})" }, { 200, R"({"rev":6})" }, { 409, R"({"code":"stale"})" } };
        long long rev = -1;
        CHECK(WLA::post_job(hub.call(), make, rev).first == 409);
        CHECK(hub.asked.size() == 4);
    }
    SECTION("a known rev skips the read; another refusal is not retried")
    {
        hub.answers   = { { 409, R"({"code":"model_mismatch","error":"This file was sliced for X."})" } };
        long long rev = 9;
        const auto r  = WLA::post_job(hub.call(), make, rev);
        CHECK(r.first == 409);
        CHECK(hub.asked == std::vector<std::string>{ "POST /jobs rev=9" });
        CHECK(WLA::outcome_sentence(r.first, r.second, "U1") == "Not added to the Work List: This file was sliced for X.");
    }
    SECTION("no hub")
    {
        long long rev = -1;
        const auto r  = WLA::post_job(hub.call(), make, rev);
        CHECK(r.first == 503);
        CHECK(hub.asked.size() == 1);
        CHECK(WLA::outcome_sentence(r.first, r.second, "") == "Not added to the Work List: The phone hub did not answer.");
        CHECK(WLA::outcome_sentence(502, "", "") == "Not added to the Work List: the phone hub did not answer.");
    }
    CHECK(WLA::outcome_sentence(200, "{}", "Any Snapmaker U1") == "Added to the Work List (Any Snapmaker U1).");
    CHECK(WLA::outcome_sentence(418, "garbage", "") == "Not added to the Work List: the hub refused (418).");
}

TEST_CASE("work list add: the archive sidecar keeps the nozzle diameters", "[WorkList]")
{
    GUI::GcodeArchive::Meta m;
    m.printer_model    = "Bambu Lab H2D";
    m.nozzle_diameters = { 0.4, 0.8 };
    m.bed_type         = "textured_plate";
    const json side    = GUI::GcodeArchive::sidecar_json(m);
    CHECK(side["nozzle_diameters"] == json::array({ 0.4, 0.8 }));
    CHECK(side["bed_type"] == "textured_plate");
    CHECK(GUI::GcodeArchive::nozzle_diameters_of(side) == std::vector<double>{ 0.4, 0.8 });

    // A record written before the Work List has none, and the sidecar carries no empty field.
    GUI::GcodeArchive::Meta old;
    const json o = GUI::GcodeArchive::sidecar_json(old);
    CHECK_FALSE(o.contains("nozzle_diameters"));
    CHECK_FALSE(o.contains("bed_type"));
    CHECK(GUI::GcodeArchive::nozzle_diameters_of(o).empty());
    // Garbage reads as nothing, never throws.
    CHECK(GUI::GcodeArchive::nozzle_diameters_of(json{ { "nozzle_diameters", "0.4" } }).empty());
    CHECK(GUI::GcodeArchive::nozzle_diameters_of(json{ { "nozzle_diameters", json::array({ 0.4, "x", -1, 0, 0.6 }) } }) == std::vector<double>{ 0.4, 0.6 });
    CHECK(GUI::GcodeArchive::nozzle_diameters_of(json()).empty());
}

TEST_CASE("work list page: a drag of outside files asks for the drop target", "[WorkList]")
{
    CHECK(WorkListPage::parse_message("worklist_drag").kind == WorkListPage::Message::Kind::Drag);
    CHECK(WorkListPage::parse_message("worklist_drag:x").kind == WorkListPage::Message::Kind::Invalid);
    CHECK(WorkListPage::parse_message("worklist_dragx").kind == WorkListPage::Message::Kind::Invalid);
}

// ---- PR 11: the print button's "Add to Work List" ------------------------------------------------------

TEST_CASE("work list add: toolheads chosen on the Prepare tab become the job's mapping", "[WorkList]")
{
    const std::map<int, int> chosen = { { 0, 2 }, { 1, 0 }, { 3, 7 }, { 5, 1 } };
    CHECK(WLA::toolheads_wire(chosen, { 0, 1 }, 4) == "0:2,1:0");
    CHECK(WLA::toolheads_wire(chosen, { 1, 2 }, 4) == "1:0"); // only one of two was chosen: the other stays automatic
    CHECK(WLA::toolheads_wire(chosen, { 3 }, 4).empty());     // no such toolhead
    CHECK(WLA::toolheads_wire({}, { 0, 1 }, 4).empty());
    // An empty wire is an automatic mapping.
    CHECK(WLA::mapping_json("slots", WLA::toolheads_wire({}, { 0 }, 4)) == "auto");
}

TEST_CASE("work list add: a printer the hub will not have sends the job to the pool", "[WorkList]")
{
    for (const char* code : { "unknown_printer", "not_a_target", "model_mismatch" })
        CHECK(WLA::printer_refused(409, json{ { "error", "x" }, { "code", code } }.dump()));
    for (const char* code : { "too_many_jobs", "too_many_bytes", "stale", "no_hub", "read_only" })
        CHECK_FALSE(WLA::printer_refused(409, json{ { "error", "x" }, { "code", code } }.dump()));
    CHECK_FALSE(WLA::printer_refused(200, "{}"));
    CHECK_FALSE(WLA::printer_refused(502, ""));
}

TEST_CASE("work list add: a job no printer can take says why", "[WorkList]")
{
    int  calls = 0;
    json list  = { { "rev", 3 },
                   { "jobs", json::array({ { { "id", "a" }, { "compat", { { "pool", true }, { "state", "none" }, { "text", "No printer." } } } },
                                           { { "id", "b" }, { "compat", { { "pool", true }, { "state", "waiting" }, { "text", "Busy." } } } } }) } };
    const WLA::Call hub = [&](const std::string&, const std::string&, const std::string&) {
        ++calls;
        return std::make_pair(200, list.dump());
    };
    CHECK(WLA::pool_problem(hub, "a") == "No printer.");
    CHECK(WLA::pool_problem(hub, "b").empty()); // one can, later
    CHECK(WLA::pool_problem(hub, "c").empty());
    CHECK(calls == 3);
    CHECK(WLA::pool_problem(hub, "").empty());
    CHECK(calls == 3);
    CHECK(WLA::pool_problem([](const std::string&, const std::string&, const std::string&) { return std::make_pair(503, std::string()); }, "a").empty());
}

TEST_CASE("work list add: one line for every sliced plate", "[WorkList]")
{
    CHECK(WLA::all_plates_sentence(3, 3, "U1 left", "") == "3 sliced plates added to the Work List (U1 left).");
    CHECK(WLA::all_plates_sentence(1, 1, "Any Snapmaker U1", "") == "1 sliced plate added to the Work List (Any Snapmaker U1).");
    CHECK(WLA::all_plates_sentence(2, 5, "U1 left", "Not added to the Work List: the Work List is full.") ==
          "2 of 5 sliced plates added to the Work List (U1 left). The Work List is full.");
    CHECK(WLA::all_plates_sentence(0, 5, "", "Not added to the Work List: The phone hub is not running.") ==
          "Not added to the Work List: The phone hub is not running.");
}
