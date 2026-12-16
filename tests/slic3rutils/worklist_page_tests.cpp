#include <catch2/catch.hpp>

#include "slic3r/Utils/WorkListPage.hpp"

#include <string>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

using namespace Slic3r;
using namespace Slic3r::WorkListPage;
using json = nlohmann::json;
using Kind = Message::Kind;

// The Work List tab's messages and file reading (tests/design_work_list_queue.md, PR 3).

TEST_CASE("Work List page: plain messages", "[WorkList]")
{
    CHECK(parse_message("worklist_get").kind == Kind::Get);
    CHECK(parse_message("worklist_history").kind == Kind::History);
    Message p = parse_message("worklist_pause:1");
    CHECK(p.kind == Kind::Pause);
    CHECK(p.paused);
    p = parse_message("worklist_pause:0");
    CHECK(p.kind == Kind::Pause);
    CHECK_FALSE(p.paused);
    CHECK(parse_message("worklist_pause:2").kind == Kind::Invalid);
    CHECK(parse_message("worklist_pause").kind == Kind::Invalid);
}

TEST_CASE("Work List page: no message starts or sends a job", "[WorkList]")
{
    for (const char* raw : { "worklist_start", "worklist_start:j1", "worklist_start:0:j1", "worklist_send:j1", "worklist_run:j1",
                             "worklist_dispatch:j1", "worklist_print:j1", "worklist_plate_clear_and_start:sm:U1",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"start\":\"auto\"}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"state\":\"ready\"}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":1,\"mapping\":[0]}" })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    // An edit may carry other fields, but only the editable ones reach the hub.
    const Message m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":3,\"hold\":true,\"start\":\"auto\",\"state\":\"ready\"}");
    REQUIRE(m.kind == Kind::Edit);
    CHECK(m.body == json({ { "rev", 3 }, { "hold", true } }));
}

TEST_CASE("Work List page: plate and add files take ids with colons", "[WorkList]")
{
    Message m = parse_message("worklist_plate:sm:U1-0001");
    CHECK(m.kind == Kind::Plate);
    CHECK(m.id == "sm:U1-0001");
    m = parse_message("worklist_plate:01P00A123456789");
    CHECK(m.kind == Kind::Plate);
    CHECK(parse_message("worklist_plate:").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:host").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:connect").kind == Kind::Invalid);
    CHECK(parse_message("worklist_plate:sm:../x").kind == Kind::Invalid);

    m = parse_message("worklist_add_files");
    CHECK(m.kind == Kind::AddFiles);
    CHECK(m.id.empty());
    m = parse_message("worklist_add_files:ph:moon-1");
    CHECK(m.kind == Kind::AddFiles);
    CHECK(m.id == "ph:moon-1");
    CHECK(parse_message("worklist_add_files:a b").kind == Kind::Invalid);
}

TEST_CASE("Work List page: move and remove carry the revision", "[WorkList]")
{
    Message m = parse_message("worklist_move:7:j2:j1");
    REQUIRE(m.kind == Kind::Move);
    CHECK(m.rev == 7);
    CHECK(m.id == "j2");
    CHECK(m.before == "j1");
    m = parse_message("worklist_move:7:j2:");
    REQUIRE(m.kind == Kind::Move);
    CHECK(m.before.empty());
    CHECK(parse_message("worklist_move:7:j2:j2").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move::j2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:-1:j2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:7:j/2:j1").kind == Kind::Invalid);
    CHECK(parse_message("worklist_move:7:j2").kind == Kind::Invalid);

    m = parse_message("worklist_remove:4:j9");
    REQUIRE(m.kind == Kind::Remove);
    CHECK(m.rev == 4);
    CHECK(m.id == "j9");
    CHECK(parse_message("worklist_remove:4:").kind == Kind::Invalid);
    CHECK(parse_message("worklist_remove:x:j9").kind == Kind::Invalid);
    CHECK(parse_message("worklist_remove:4:../j9").kind == Kind::Invalid);
}

TEST_CASE("Work List page: edits", "[WorkList]")
{
    Message m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"note\":\"blue first\",\"target\":{\"printer\":\"sm:U1-2\"}}");
    REQUIRE(m.kind == Kind::Edit);
    CHECK(m.id == "j1");
    CHECK(m.rev == 2);
    CHECK(m.body == json({ { "rev", 2 }, { "note", "blue first" }, { "target", { { "printer", "sm:U1-2" } } } }));
    m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"model\":\"Snapmaker U1\"}}");
    CHECK(m.kind == Kind::Edit);
    m = parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"not_before\":1800000000}");
    CHECK(m.kind == Kind::Edit);

    // Refused: no id, no rev, wrong types, nothing to change, a target that is not one thing.
    for (const char* raw : { "worklist_edit:{\"rev\":2,\"hold\":true}", "worklist_edit:{\"id\":\"j1\",\"hold\":true}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":\"2\",\"hold\":true}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"hold\":\"yes\"}", "worklist_edit:{\"id\":\"j1\",\"rev\":2}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"printer\":\"host\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"printer\":\"sm:a\",\"model\":\"U1\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"target\":{\"model\":\"\"}}",
                             "worklist_edit:{\"id\":\"j1\",\"rev\":2,\"not_before\":-5}", "worklist_edit:[1,2]", "worklist_edit:{bad" })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    CHECK(parse_message("worklist_edit:{\"id\":\"j1\",\"rev\":2,\"note\":\"" + std::string(1001, 'x') + "\"}").kind == Kind::Invalid);
}

TEST_CASE("Work List page: garbage is refused", "[WorkList]")
{
    for (const char* raw : { "", "worklist_", "worklist_getx", "printers_get", "WORKLIST_GET", "worklist_get " })
        CHECK(parse_message(raw).kind == Kind::Invalid);
    CHECK(parse_message("worklist_get" + std::string(70000, ' ')).kind == Kind::Invalid);
}

TEST_CASE("Work List page: durations", "[WorkList]")
{
    CHECK(parse_duration("1h 2m 3s") == 3723);
    CHECK(parse_duration("1d 0h 5m 0s") == 86700);
    CHECK(parse_duration("45s") == 45);
    CHECK(parse_duration("") == 0);
    CHECK(parse_duration("12") == 0);
    CHECK(parse_duration("1x") == 0);
}

TEST_CASE("Work List page: what a .gcode says about itself", "[WorkList]")
{
    const std::string text = "; generated by EdgeSlicer\n"
                             "; estimated printing time (normal mode) = 1h 2m 3s\n"
                             "G1 X0\n"
                             "; printer_model = Snapmaker U1\n"
                             "; nozzle_diameter = 0.4,0.4,0.4,0.4\n"
                             "; filament_type = PLA;PETG\n"
                             "; filament_colour = #FF0000;#00FF00\n";
    const FileMeta m = read_gcode_meta(text);
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.nozzles == std::vector<double>{ 0.4, 0.4, 0.4, 0.4 });
    CHECK(m.filament_types == std::vector<std::string>{ "PLA", "PETG" });
    CHECK(m.filament_colours == std::vector<std::string>{ "#FF0000", "#00FF00" });
    CHECK(m.estimated_time_s == 3723);

    // A broken nozzle list is no list; missing lines leave fields empty.
    const FileMeta b = read_gcode_meta("; nozzle_diameter = 0.4,abc\nG28\n");
    CHECK(b.nozzles.empty());
    CHECK(b.printer_model.empty());
    CHECK(b.estimated_time_s == 0);
}

TEST_CASE("Work List page: add body", "[WorkList]")
{
    FileMeta m;
    m.printer_model    = "Snapmaker U1";
    m.nozzles          = { 0.4 };
    m.filament_types   = { "PLA", "PETG" };
    m.filament_colours = { "#FF0000" };
    m.estimated_time_s = 60;
    json b = add_body("C:/x/y/Cube.gcode", m, "", 5);
    CHECK(b["rev"] == 5);
    CHECK(b["file"] == "C:/x/y/Cube.gcode");
    CHECK(b["job"]["title"] == "Cube.gcode");
    CHECK(b["job"]["start"] == "manual");
    CHECK(b["job"]["target"] == json({ { "model", "Snapmaker U1" } }));
    CHECK(b["job"]["sliced_for"]["printer_model"] == "Snapmaker U1");
    REQUIRE(b["job"]["filaments"].size() == 2);
    CHECK(b["job"]["filaments"][1]["type"] == "PETG");
    CHECK(b["job"]["filaments"][1]["colour"] == "");

    b = add_body("C:\\x\\Plate 1.gcode", m, "sm:U1-1", 0);
    CHECK(b["job"]["title"] == "Plate 1.gcode");
    CHECK(b["job"]["target"] == json({ { "printer", "sm:U1-1" } }));
}

TEST_CASE("Work List page: reading a file's head and tail", "[WorkList]")
{
    namespace fs        = boost::filesystem;
    const fs::path dir  = fs::temp_directory_path() / fs::unique_path("worklist_page_%%%%-%%%%");
    fs::create_directories(dir);
    const fs::path file = dir / "big.gcode";
    {
        boost::nowide::ofstream f(file.string(), std::ios::binary);
        f << "; printer_model = Snapmaker U1\n";
        const std::string filler(1000, 'G');
        for (int i = 0; i < 600; ++i) f << filler << "\n"; // ~600 KB: the middle is not read
        f << "; filament_type = PLA\n; estimated printing time (normal mode) = 2m 0s\n";
    }
    const FileMeta m = read_file_meta(file.string());
    CHECK(m.printer_model == "Snapmaker U1");
    CHECK(m.filament_types == std::vector<std::string>{ "PLA" });
    CHECK(m.estimated_time_s == 120);
    CHECK(read_file_meta((dir / "missing.gcode").string()).printer_model.empty());
    CHECK(read_file_meta((dir / "x.gcode.3mf").string()).printer_model.empty());
    fs::remove_all(dir);
}

TEST_CASE("Work List page: printer rows in the Work List's own words", "[WorkList]")
{
    const long long now  = 1800000000;
    const json      rows = json::array({
        // A Snapmaker U1 standing idle, watched and current: the plate may be confirmed.
        { { "id", "sm:U1-1" }, { "name", "U1 left" }, { "model", "Snapmaker U1" }, { "online", true }, { "watched", true },
          { "status_at", now - 2 }, { "print_status", "standby" }, { "stale", false } },
        // Printing: no plate button.
        { { "id", "sm:U1-2" }, { "name", "U1 right" }, { "online", true }, { "watched", true }, { "print_status", "printing" } },
        // Idle but the hub's row is stale.
        { { "id", "sm:U1-3" }, { "online", true }, { "watched", true }, { "print_status", "standby" }, { "stale", true } },
        // A word nobody knows.
        { { "id", "ph:moon-1" }, { "alias", "Voron" }, { "online", true }, { "watched", true }, { "status", "INIT" } },
        // Offline.
        { { "id", "ph:moon-2" }, { "online", false }, { "watched", false }, { "status", "standby" } },
        // Not watched (a cloud list row): idle, but no plate.
        { { "id", "ph:moon-3" }, { "online", true }, { "watched", false }, { "status", "complete" } },
        // Not Work List targets, and garbage.
        { { "id", "host" }, { "online", true } }, { { "id", "connect" } }, 5, { { "name", "no id" } } });
    const json out = page_rows(rows, now);
    REQUIRE(out.size() == 6);
    CHECK(out[0] == json({ { "id", "sm:U1-1" }, { "name", "U1 left" }, { "model", "Snapmaker U1" }, { "online", true },
                           { "state", "idle" }, { "plate_offered", true } }));
    CHECK(out[1]["state"] == "printing");
    CHECK(out[1]["plate_offered"] == false);
    CHECK(out[2]["state"] == "unknown");
    CHECK(out[2]["plate_offered"] == false);
    CHECK(out[2]["name"] == "sm:U1-3");
    CHECK(out[3]["name"] == "Voron");
    CHECK(out[3]["state"] == "unknown");
    CHECK(out[3]["plate_offered"] == false);
    CHECK(out[4]["state"] == "offline");
    CHECK(out[5]["state"] == "finished");
    CHECK(out[5]["plate_offered"] == false);
    CHECK(page_rows(json::object(), now).empty());
}
