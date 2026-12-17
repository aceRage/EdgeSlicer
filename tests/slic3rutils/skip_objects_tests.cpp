// Skip objects v1 (P0, Moonraker printers): the hub half of the contract in
// ~/edgebuild-mac/handoff/skip_objects_v1_contract.md. The fixtures in skip_objects_v1/ are the
// contract's own, copied byte for byte; the app decodes the same files, so the JSON built here must
// match their keys and types (and, for the inputs they were written from, their values).

#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/SkipObjects.hpp"

#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <sstream>
#include <string>
#include <ctime>
#include <vector>

using nlohmann::json;
namespace SO = Slic3r::GUI::SkipObjects;

namespace {

json fixture(const std::string& name)
{
    boost::nowide::ifstream in(std::string(SKIP_OBJECTS_V1_FIXTURES_DIR) + "/" + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return json::parse(ss.str());
}

// The JSON type as a client decodes it: an integer is an integer whatever its sign.
std::string type_of(const json& j)
{
    if (j.is_number_float()) return "float";
    if (j.is_number_integer()) return "integer";
    return j.type_name();
}

// The first place `got` differs from `want` in keys or types ("" = none). Arrays are compared
// element by element when they have the same length, else every element of `got` against the first
// of `want` (an empty array on either side says nothing about element types).
std::string shape_diff(const json& got, const json& want, const std::string& at = "$")
{
    if (type_of(got) != type_of(want)) return at + ": " + type_of(got) + " where the fixture has " + type_of(want);
    if (want.is_object()) {
        for (auto it = want.begin(); it != want.end(); ++it) {
            if (!got.contains(it.key())) return at + "." + it.key() + ": missing";
            const std::string d = shape_diff(got[it.key()], it.value(), at + "." + it.key());
            if (!d.empty()) return d;
        }
        for (auto it = got.begin(); it != got.end(); ++it)
            if (!want.contains(it.key())) return at + "." + it.key() + ": not in the fixture";
    } else if (want.is_array() && !want.empty() && !got.empty()) {
        for (size_t i = 0; i < got.size(); ++i) {
            const std::string d = shape_diff(got[i], want[got.size() == want.size() ? i : 0], at + "[" + std::to_string(i) + "]");
            if (!d.empty()) return d;
        }
    }
    return "";
}

// The Moonraker answer (result.status) the objects_printing fixture describes. Integers where a
// printer may well send them: the JSON must carry floats regardless.
json printing_status()
{
    return json::parse(R"({
        "print_stats": {"state": "printing"},
        "toolhead": {"axis_minimum": [0, 0, -2.5, 0], "axis_maximum": [270, 270, 250.0, 0]},
        "exclude_object": {
            "objects": [
                {"name": "CUBE_ID_0_COPY_0", "center": [100, 100], "polygon": [[90, 90], [110, 90], [110, 110], [90, 110]]},
                {"name": "CUBE_ID_0_COPY_1", "center": [140.0, 100.0], "polygon": [[130, 90], [150, 90], [150, 110], [130, 110]]},
                {"name": "BENCHY_3DBENCHY_ID_1_COPY_0", "center": [120, 160], "polygon": [[100, 150], [140, 150], [140, 172], [100, 172]]}
            ],
            "excluded_objects": ["CUBE_ID_0_COPY_1"],
            "current_object": "CUBE_ID_0_COPY_0"
        }
    })");
}

SO::State state_of(const std::vector<std::string>& ids, const std::vector<std::string>& excluded = {}, const std::string& current = "")
{
    SO::State s;
    s.supported = true;
    for (const std::string& id : ids) {
        SO::Object o;
        o.id = id;
        s.objects.push_back(o);
    }
    s.excluded = excluded;
    s.current  = current;
    return s;
}

} // namespace

// ---- the fixtures ------------------------------------------------------------------------------------

TEST_CASE("Skip objects: /objects for a printing U1 is objects_printing.json", "[SkipObjects]")
{
    const json        want   = fixture("objects_printing.json");
    const json        status = printing_status();
    const SO::State   s      = SO::parse_status(status);
    const SO::Bed     bed    = SO::parse_bed(status);
    const std::string state  = status["print_stats"]["state"];
    REQUIRE_FALSE(SO::objects_refusal(state, s).refused());
    const json got = SO::objects_json(json{ { "id", "sm:u1-a1b2" }, { "name", "U1" }, { "kind", "snapmaker" } }, state, s, bed);
    INFO(got.dump());
    CHECK(shape_diff(got, want) == "");
    CHECK(got == want);
}

TEST_CASE("Skip objects: /objects without outlines is objects_no_outlines.json", "[SkipObjects]")
{
    const json      want   = fixture("objects_no_outlines.json");
    const json      status = json::parse(R"({
        "print_stats": {"state": "paused"},
        "exclude_object": {
            "objects": [{"name": "PART_A_ID_0_COPY_0", "center": [100, 100]}, {"name": "PART_B_ID_1_COPY_0", "polygon": []}],
            "excluded_objects": [],
            "current_object": "PART_B_ID_1_COPY_0"
        }
    })");
    const SO::State s      = SO::parse_status(status);
    // No axis limits from the printer: the printer preset's bed shape, a 350 mm Voron.
    SO::Bed bed = SO::parse_bed(status);
    CHECK_FALSE(bed.known);
    bed = SO::bed_from_shape({ { 0, 0 }, { 350, 0 }, { 350, 350 }, { 0, 350 } });
    REQUIRE_FALSE(SO::objects_refusal("paused", s).refused());
    const json got = SO::objects_json(json{ { "id", "host" }, { "name", "Voron" }, { "kind", "printhost" } }, "paused", s, bed);
    INFO(got.dump());
    CHECK(shape_diff(got, want) == "");
    CHECK(got == want);
}

TEST_CASE("Skip objects: labels off is objects_labels_off.json", "[SkipObjects]")
{
    const json      want = fixture("objects_labels_off.json");
    const SO::State s    = SO::parse_status(json::parse(R"({"exclude_object": {"objects": [], "excluded_objects": [], "current_object": null}})"));
    CHECK(s.supported);
    const SO::Refusal r = SO::objects_refusal("printing", s);
    REQUIRE(r.refused());
    CHECK(r.status == 409);
    const json got = SO::error_json(r);
    CHECK(shape_diff(got, want) == "");
    CHECK(got == want);
}

TEST_CASE("Skip objects: the printer rows are printers_rows.json", "[SkipObjects]")
{
    const json want = fixture("printers_rows.json");
    REQUIRE(want.size() == 4);

    const SO::State printing = SO::parse_status(printing_status());
    const json      u1       = SO::row_json("printing", printing);
    CHECK(shape_diff(u1, want["printing_u1"]["skip_objects"]) == "");
    CHECK(u1 == want["printing_u1"]["skip_objects"]);

    const json labels_off = SO::row_json("printing", state_of({}));
    CHECK(shape_diff(labels_off, want["u1_labels_off"]["skip_objects"]) == "");
    CHECK(labels_off == want["u1_labels_off"]["skip_objects"]);

    const json bambu = SO::unavailable_json("not_yet", SO::Msg::NOT_YET);
    CHECK(shape_diff(bambu, want["bambu"]["skip_objects"]) == "");
    CHECK(bambu == want["bambu"]["skip_objects"]);

    const json idle = SO::row_json("standby", printing);
    CHECK(shape_diff(idle, want["idle_u1"]["skip_objects"]) == "");
    CHECK(idle == want["idle_u1"]["skip_objects"]);

    // Every other reason has the unavailable shape too, with a message of its own.
    for (const json& j : { SO::row_json("printing", SO::State()), SO::unavailable_json("offline", SO::Msg::OFFLINE) }) {
        CHECK(shape_diff(j, want["bambu"]["skip_objects"]) == "");
        CHECK_FALSE(j["message"].get<std::string>().empty());
    }
    CHECK(SO::row_json("printing", SO::State())["reason"] == "unsupported");
    CHECK(SO::row_json("paused", printing)["available"] == true);
    // Not printing wins over a reading without the module (a status query that timed out has neither).
    CHECK(SO::row_json("", SO::State())["reason"] == "not_printing");
}

TEST_CASE("Skip objects: a printer that is not printing answers 200 with can_skip false", "[SkipObjects]")
{
    const SO::State s = SO::parse_status(printing_status());
    for (const char* state : { "standby", "complete", "cancelled", "error", "" }) {
        DYNAMIC_SECTION("state '" << state << "'")
        {
            REQUIRE_FALSE(SO::objects_refusal(state, s).refused());
            REQUIRE_FALSE(SO::objects_refusal(state, state_of({})).refused()); // labels_off is about a running print
            const json j = SO::objects_json(json{ { "id", "sm:x" }, { "name", "U1" }, { "kind", "snapmaker" } }, state, s, SO::Bed());
            CHECK(j["printing"] == false);
            CHECK(j["can_skip"] == false);
            CHECK(j["reason"] == "not_printing");
            CHECK(j["message"] == SO::Msg::NOT_PRINTING);
            CHECK(j["bed"].is_null());
            CHECK(j["objects"].size() == 3);
        }
    }
    const json printing = SO::objects_json(json::object(), "printing", s, SO::Bed());
    CHECK_FALSE(printing.contains("reason"));
    CHECK_FALSE(printing.contains("message"));
}

// ---- parsing the printer ---------------------------------------------------------------------------

TEST_CASE("Skip objects: Klipper's exclude_object status", "[SkipObjects]")
{
    SECTION("no module: left out, null, {} or without objects")
    {
        CHECK_FALSE(SO::parse_status(json::parse(R"({"print_stats": {"state": "printing"}})")).supported);
        CHECK_FALSE(SO::parse_status(json::parse(R"({"exclude_object": null})")).supported);
        CHECK_FALSE(SO::parse_status(json::parse(R"({"exclude_object": {}})")).supported);
        CHECK_FALSE(SO::parse_status(json::parse(R"({"exclude_object": {"excluded_objects": []}})")).supported);
        CHECK_FALSE(SO::parse_status(json::parse(R"([])")).supported);
        CHECK_FALSE(SO::parse_status(json()).supported);
    }
    SECTION("objects, the printer's order; entries without a name dropped, bad points dropped")
    {
        const SO::State s = SO::parse_status(json::parse(R"({"exclude_object": {
            "objects": [{"name": "B_ID_1_COPY_0", "center": [1, 2], "polygon": [[0, 0], [1], "x", [2, 2]]},
                        {"center": [5, 5]}, {"name": ""}, {"name": 7},
                        {"name": "A_ID_0_COPY_0", "center": "here"}],
            "excluded_objects": ["A_ID_0_COPY_0", 3],
            "current_object": null}})"));
        CHECK(s.supported);
        REQUIRE(s.objects.size() == 2);
        CHECK(s.objects[0].id == "B_ID_1_COPY_0");
        CHECK(s.objects[0].has_center);
        CHECK(s.objects[0].center.x == 1.0);
        CHECK(s.objects[0].center.y == 2.0);
        REQUIRE(s.objects[0].polygon.size() == 2);
        CHECK(s.objects[0].polygon[1].x == 2.0);
        CHECK(s.objects[1].id == "A_ID_0_COPY_0");
        CHECK_FALSE(s.objects[1].has_center);
        CHECK(s.objects[1].polygon.empty());
        CHECK(s.excluded == std::vector<std::string>{ "A_ID_0_COPY_0" });
        CHECK(s.current.empty());
        CHECK(s.skipped_count() == 1);
        CHECK(s.is_excluded("a_id_0_copy_0")); // case-insensitive
    }
    SECTION("an excluded name that is not an object is not counted")
    {
        const SO::State s = state_of({ "A_ID_0_COPY_0", "B_ID_1_COPY_0" }, { "GONE", "B_ID_1_COPY_0" });
        CHECK(s.skipped_count() == 1);
        CHECK(SO::row_json("printing", s) == json{ { "available", true }, { "total", 2 }, { "skipped", 1 } });
    }
}

TEST_CASE("Skip objects: the bed from the toolhead's axis limits", "[SkipObjects]")
{
    const SO::Bed b = SO::parse_bed(json::parse(R"({"toolhead": {"axis_minimum": [-5, 2.5, 0, 0], "axis_maximum": [300, 310, 300, 0]}})"));
    REQUIRE(b.known);
    CHECK(SO::bed_json(b) == json::parse(R"({"min": [-5.0, 2.5], "max": [300.0, 310.0]})"));
    CHECK(SO::bed_json(b)["min"][0].is_number_float());
    CHECK_FALSE(SO::parse_bed(json::parse(R"({"toolhead": {"axis_minimum": [0, 0, 0, 0]}})")).known);
    CHECK_FALSE(SO::parse_bed(json::parse(R"({"toolhead": {"axis_minimum": [0], "axis_maximum": [1, 1]}})")).known);
    CHECK_FALSE(SO::parse_bed(json::parse(R"({"toolhead": {"axis_minimum": [10, 0], "axis_maximum": [10, 5]}})")).known);
    CHECK_FALSE(SO::parse_bed(json::parse(R"({"toolhead": {"axis_minimum": null, "axis_maximum": [1, 1]}})")).known);
    CHECK_FALSE(SO::parse_bed(json::object()).known);
    CHECK(SO::bed_json(SO::Bed()).is_null());

    const SO::Bed shape = SO::bed_from_shape({ { 10, 5 }, { 230, 5 }, { 230, 240 }, { 10, 240 } });
    REQUIRE(shape.known);
    CHECK(SO::bed_json(shape) == json::parse(R"({"min": [10.0, 5.0], "max": [230.0, 240.0]})"));
    CHECK_FALSE(SO::bed_from_shape({ { 0, 0 }, { 1, 1 } }).known);
    CHECK_FALSE(SO::bed_from_shape({ { 0, 0 }, { 0, 1 }, { 0, 2 } }).known);
}

// ---- display names ---------------------------------------------------------------------------------

TEST_CASE("Skip objects: display names from <obj>_ID_<n>_COPY_<m>", "[SkipObjects]")
{
    SECTION("the label's parts")
    {
        std::string base;
        long long   n = -1, m = -1;
        REQUIRE(SO::parse_label("BENCHY_3DBENCHY_ID_12_COPY_3", base, n, m));
        CHECK(base == "BENCHY_3DBENCHY");
        CHECK(n == 12);
        CHECK(m == 3);
        REQUIRE(SO::parse_label("grid_id_thing_id_3_copy_0", base, n, m)); // the last suffix; any case
        CHECK(base == "grid_id_thing");
        CHECK(n == 3);
        CHECK_FALSE(SO::parse_label("_ID_0_COPY_0", base, n, m));
        CHECK_FALSE(SO::parse_label("CUBE_ID_X_COPY_0", base, n, m));
        CHECK_FALSE(SO::parse_label("CUBE_ID_0_COPY_", base, n, m));
        CHECK_FALSE(SO::parse_label("CUBE_ID_0_COPY_0_EXTRA", base, n, m));
        CHECK_FALSE(SO::parse_label("CUBE_COPY_0", base, n, m));
        CHECK_FALSE(SO::parse_label("ORCA-PA-CALIBRATION-TEST", base, n, m));
        CHECK_FALSE(SO::parse_label("", base, n, m));
    }
    SECTION("title case per word")
    {
        CHECK(SO::title_words("BENCHY_3DBENCHY") == "Benchy 3dbenchy");
        CHECK(SO::title_words("CUBE") == "Cube");
        CHECK(SO::title_words("MY__PART_") == "My Part");
        CHECK(SO::title_words("3DBENCHY.STL") == "3dbenchy.stl");
        CHECK(SO::title_words("___").empty());
    }
    SECTION("copies: the second and later, in copy order")
    {
        const std::vector<std::string> ids = { "CUBE_ID_0_COPY_2", "CUBE_ID_0_COPY_0", "BENCHY_3DBENCHY_ID_1_COPY_0", "CUBE_ID_0_COPY_1" };
        CHECK(SO::display_names(ids) == std::vector<std::string>{ "Cube (3)", "Cube", "Benchy 3dbenchy", "Cube (2)" });
        // Copy numbers that do not start at 0 (an earlier copy deleted): the rank decides.
        CHECK(SO::display_names({ "PART_ID_4_COPY_5", "PART_ID_4_COPY_3" }) == std::vector<std::string>{ "Part (2)", "Part" });
        // Two objects that share a name are not copies of each other.
        CHECK(SO::display_names({ "CUBE_ID_0_COPY_0", "CUBE_ID_1_COPY_0" }) == std::vector<std::string>{ "Cube", "Cube" });
        // One object alone has no number.
        CHECK(SO::display_names({ "CUBE_ID_0_COPY_7" }) == std::vector<std::string>{ "Cube" });
    }
    SECTION("an id that does not parse is its own name")
    {
        CHECK(SO::display_names({ "ORCA-PA-CALIBRATION-TEST", "_ID_0_COPY_0", "CUBE_ID_0_COPY_0", "___ID_1_COPY_0" }) ==
              std::vector<std::string>{ "ORCA-PA-CALIBRATION-TEST", "_ID_0_COPY_0", "Cube", "___ID_1_COPY_0" });
    }
    SECTION("an object loaded from a file keeps its extension in the label")
    {
        CHECK(SO::display_names({ "3DBENCHY.STL_ID_0_COPY_0", "3DBENCHY.STL_ID_0_COPY_1" }) ==
              std::vector<std::string>{ "3dbenchy.stl", "3dbenchy.stl (2)" });
    }
}

// ---- POST .../control action=skip_objects -----------------------------------------------------------

TEST_CASE("Skip objects: the form checks (bad_ids, confirm)", "[SkipObjects]")
{
    std::vector<std::string> ids;
    auto refused = [&](const std::string& csv, bool confirm) { return SO::check_form(csv, confirm, ids); };

    for (const char* csv : { "", ",", " ", "A,,B", "A B", "A;B", "A#1", "A\tB", "A,\nB" }) {
        DYNAMIC_SECTION("bad ids '" << csv << "'")
        {
            const SO::Refusal r = refused(csv, true);
            CHECK(r.status == 400);
            CHECK(r.code == "bad_ids");
            CHECK_FALSE(r.message.empty());
        }
    }
    SECTION("too long and too many")
    {
        CHECK(refused(std::string(256, 'A'), true).code == "bad_ids");
        std::string many;
        for (int i = 0; i < 501; ++i) many += (i ? "," : "") + std::string("O") + std::to_string(i);
        CHECK(refused(many, true).code == "bad_ids");
        CHECK(refused(std::string(64 * 1024 + 1, 'A'), true).code == "bad_ids");
    }
    SECTION("no confirm=1")
    {
        const SO::Refusal r = refused("CUBE_ID_0_COPY_0", false);
        CHECK(r.status == 400);
        CHECK(r.code == "confirm");
        CHECK(SO::error_json(r) == json{ { "error", "confirm" }, { "code", 400 }, { "message", SO::Msg::CONFIRM } });
        // The ids are looked at first: a request with neither is told about the ids.
        CHECK(refused("", false).code == "bad_ids");
    }
    SECTION("good ids: trimmed, duplicates dropped case-insensitively, order kept")
    {
        const SO::Refusal r = refused(" CUBE_ID_0_COPY_1 ,cube_id_0_copy_0,CUBE_ID_0_COPY_1,3DBENCHY.STL_ID_1_COPY_0", true);
        CHECK_FALSE(r.refused());
        CHECK(ids == std::vector<std::string>{ "CUBE_ID_0_COPY_1", "cube_id_0_copy_0", "3DBENCHY.STL_ID_1_COPY_0" });
    }
    SECTION("valid_id")
    {
        CHECK(SO::valid_id("CUBE_ID_0_COPY_0"));
        CHECK(SO::valid_id("cube_id_0_copy_0"));
        CHECK(SO::valid_id("3DBENCHY.STL_ID_0_COPY_0"));
        CHECK(SO::valid_id("PART-V2_ID_3_COPY_1"));
        CHECK_FALSE(SO::valid_id(""));
        CHECK_FALSE(SO::valid_id("A B"));
        CHECK_FALSE(SO::valid_id("A\nEXCLUDE_OBJECT_DEFINE"));
        CHECK_FALSE(SO::valid_id("A;M112"));
        CHECK_FALSE(SO::valid_id("A#"));
        CHECK_FALSE(SO::valid_id(std::string("A\0B", 3)));
    }
}

TEST_CASE("Skip objects: the checks against the printer", "[SkipObjects]")
{
    const SO::State three = SO::parse_status(printing_status()); // CUBE copies 0 and 1 (1 skipped), BENCHY
    std::vector<std::string> out;
    auto check = [&](std::vector<std::string> ids, const std::string& state, const SO::State& s) { return SO::check_against(ids, state, s, out); };

    SECTION("unsupported: no exclude_object module")
    {
        const SO::Refusal r = check({ "CUBE_ID_0_COPY_0" }, "printing", SO::State());
        CHECK(r.status == 501);
        CHECK(r.code == "unsupported");
    }
    SECTION("not_printing")
    {
        for (const char* st : { "standby", "complete", "cancelled", "error", "" }) {
            const SO::Refusal r = check({ "CUBE_ID_0_COPY_0" }, st, three);
            CHECK(r.status == 409);
            CHECK(r.code == "not_printing");
        }
    }
    SECTION("labels_off: printing, no objects")
    {
        const SO::Refusal r = check({ "CUBE_ID_0_COPY_0" }, "printing", state_of({}));
        CHECK(r.status == 409);
        CHECK(r.code == "labels_off");
        CHECK(r.message == SO::Msg::LABELS_OFF);
    }
    SECTION("unknown_object names the id")
    {
        const SO::Refusal r = check({ "CUBE_ID_0_COPY_0", "GHOST_ID_9_COPY_0" }, "printing", three);
        CHECK(r.status == 409);
        CHECK(r.code == "unknown_object");
        CHECK(r.message.find("GHOST_ID_9_COPY_0") != std::string::npos);
        CHECK(out.empty());
    }
    SECTION("already_skipped names the id")
    {
        const SO::Refusal r = check({ "cube_id_0_copy_1" }, "printing", three);
        CHECK(r.status == 409);
        CHECK(r.code == "already_skipped");
        CHECK(r.message.find("CUBE_ID_0_COPY_1") != std::string::npos);
    }
    SECTION("would_skip_all: every object not yet skipped")
    {
        const SO::Refusal r = check({ "CUBE_ID_0_COPY_0", "BENCHY_3DBENCHY_ID_1_COPY_0" }, "printing", three);
        CHECK(r.status == 400);
        CHECK(r.code == "would_skip_all");
        CHECK(r.message == "That would skip every object left. Use Stop instead.");
        CHECK(SO::error_json(r) == json{ { "error", "would_skip_all" }, { "code", 400 }, { "message", SO::Msg::WOULD_SKIP_ALL } });
        CHECK(out.empty());
        // A single-object print: its one object is everything left.
        CHECK(check({ "ONLY_ID_0_COPY_0" }, "printing", state_of({ "ONLY_ID_0_COPY_0" })).code == "would_skip_all");
        // The same id twice is still one object.
        CHECK(check({ "A_ID_0_COPY_0", "a_id_0_copy_0" }, "printing", state_of({ "A_ID_0_COPY_0", "B_ID_1_COPY_0" })).refused() == false);
    }
    SECTION("accepted: the printer's own spelling, request order, paused too")
    {
        for (const char* st : { "printing", "paused" }) {
            const SO::Refusal r = check({ "benchy_3dbenchy_id_1_copy_0" }, st, three);
            CHECK_FALSE(r.refused());
            CHECK(out == std::vector<std::string>{ "BENCHY_3DBENCHY_ID_1_COPY_0" });
        }
        const SO::State four = state_of({ "A_ID_0_COPY_0", "B_ID_1_COPY_0", "C_ID_2_COPY_0", "D_ID_3_COPY_0" }, { "D_ID_3_COPY_0" });
        CHECK_FALSE(check({ "c_id_2_copy_0", "A_ID_0_COPY_0" }, "printing", four).refused());
        CHECK(out == std::vector<std::string>{ "C_ID_2_COPY_0", "A_ID_0_COPY_0" });
    }
    SECTION("the order of the checks: the printer's state first, then each id in request order")
    {
        CHECK(check({ "CUBE_ID_0_COPY_1", "GHOST" }, "printing", three).code == "already_skipped");
        CHECK(check({ "GHOST", "CUBE_ID_0_COPY_1" }, "printing", three).code == "unknown_object");
        CHECK(check({ "GHOST" }, "standby", SO::State()).code == "unsupported");
        CHECK(check({ "GHOST" }, "standby", three).code == "not_printing");
    }
}

TEST_CASE("Skip objects: the script is one EXCLUDE_OBJECT line per object", "[SkipObjects]")
{
    CHECK(SO::script({ "CUBE_ID_0_COPY_0" }) == "EXCLUDE_OBJECT NAME=CUBE_ID_0_COPY_0");
    CHECK(SO::script({ "CUBE_ID_0_COPY_0", "BENCHY_3DBENCHY_ID_1_COPY_0", "3DBENCHY.STL_ID_2_COPY_0" }) ==
          "EXCLUDE_OBJECT NAME=CUBE_ID_0_COPY_0\nEXCLUDE_OBJECT NAME=BENCHY_3DBENCHY_ID_1_COPY_0\nEXCLUDE_OBJECT NAME=3DBENCHY.STL_ID_2_COPY_0");
    CHECK(SO::script({}).empty());

    // From a request to the script, end to end: what the printer gets is its own spelling.
    std::vector<std::string> ids, named;
    REQUIRE_FALSE(SO::check_form("cube_id_0_copy_0", true, ids).refused());
    REQUIRE_FALSE(SO::check_against(ids, "printing", SO::parse_status(printing_status()), named).refused());
    CHECK(SO::script(named) == "EXCLUDE_OBJECT NAME=CUBE_ID_0_COPY_0");
}

TEST_CASE("Skip objects: the status query and the route", "[SkipObjects]")
{
    CHECK(SO::moonraker_query() == "exclude_object&toolhead=axis_minimum,axis_maximum");
    std::string printer;
    REQUIRE(SO::match_route("/printers/sm%3Au1-a1b2/objects", printer));
    CHECK(printer == "sm%3Au1-a1b2");
    REQUIRE(SO::match_route("/printers/host/objects", printer));
    CHECK(printer == "host");
    CHECK_FALSE(SO::match_route("/printers//objects", printer));
    CHECK_FALSE(SO::match_route("/printers/a/b/objects", printer));
    CHECK_FALSE(SO::match_route("/printers/host/objects/", printer));
    CHECK_FALSE(SO::match_route("/printers/host/objectsx", printer));
    CHECK_FALSE(SO::match_route("/objects", printer));
    CHECK_FALSE(SO::match_route("/plates/0/objects", printer));
}

// ---- ph:<id> devices are read-only here -------------------------------------------------------------

TEST_CASE("Skip objects: a ph: device's row is unsupported, read-only", "[SkipObjects]")
{
    const json      rows     = fixture("printers_rows.json");
    const SO::State printing = SO::parse_status(printing_status());
    const json      row      = SO::host_row_json("ph:voron-2", "printing", printing);
    CHECK(shape_diff(row, rows["bambu"]["skip_objects"]) == ""); // the unavailable shape
    CHECK(row == json{ { "available", false }, { "reason", "unsupported" }, { "message", "Objects can't be skipped on this printer from here." } });
    CHECK(SO::host_row_json("ph:voron-2", "standby", SO::State())["reason"] == "unsupported");
    // The preset's host and the Device tab's connect stay as they are.
    for (const char* id : { "host", "connect" }) {
        CHECK(SO::host_row_json(id, "printing", printing) == SO::row_json("printing", printing));
        CHECK(SO::host_row_json(id, "printing", printing)["available"] == true);
    }
    CHECK(SO::read_only_target("ph:x"));
    for (const char* id : { "sm:u1-a1b2", "host", "connect", "01P00A000000000", "", "ph" })
        CHECK_FALSE(SO::read_only_target(id));
}

TEST_CASE("Skip objects: GET /objects on a ph: device is 501 unsupported", "[SkipObjects]")
{
    const SO::Refusal r = SO::target_refusal("ph:voron-2");
    REQUIRE(r.refused());
    CHECK(r.status == 501);
    CHECK(r.code == "unsupported");
    CHECK(r.message == SO::Msg::READ_ONLY);
    const json body = SO::error_json(r);
    CHECK(shape_diff(body, fixture("objects_labels_off.json")) == ""); // {error, code, message}
    CHECK(body == json{ { "error", "unsupported" }, { "code", 501 }, { "message", SO::Msg::READ_ONLY } });
    for (const char* id : { "sm:u1-a1b2", "host", "connect" })
        CHECK_FALSE(SO::target_refusal(id).refused());
}

TEST_CASE("Skip objects: action=skip_objects on a ph: device is 501 unsupported", "[SkipObjects]")
{
    // As RemoteControl::prepare_skip_objects runs them: the form, then the target, then the printer.
    const std::string        form = "action=skip_objects&ids=CUBE_ID_0_COPY_0&confirm=1";
    std::vector<std::string> ids;
    REQUIRE_FALSE(SO::check_form(Slic3r::GUI::RemoteAccessForm::value(form, "ids"), true, ids).refused());
    const SO::Refusal r = SO::target_refusal("ph:voron-2");
    CHECK(r.status == 501);
    CHECK(r.code == "unsupported");
    CHECK(SO::error_json(r)["message"] == "Objects can't be skipped on this printer from here.");
    // The same request to a LAN U1 goes on to the printer's checks.
    CHECK_FALSE(SO::target_refusal("sm:u1-a1b2").refused());
}

TEST_CASE("Skip objects: the app's ids encoding round-trips through the form", "[SkipObjects]")
{
    // The app sends each id as /objects gave it, percent-encoded as UTF-8, joined with ','.
    const std::string form = "action=skip_objects&ids=3DBENCHY.STL_ID_0_COPY_0,W%C3%9CRFEL_ID_1_COPY_0&confirm=1";
    const std::string csv  = Slic3r::GUI::RemoteAccessForm::value(form, "ids");
    CHECK(csv == "3DBENCHY.STL_ID_0_COPY_0,W\xC3\x9CRFEL_ID_1_COPY_0");
    const std::vector<std::string> want = { "3DBENCHY.STL_ID_0_COPY_0", "W\xC3\x9CRFEL_ID_1_COPY_0" };
    CHECK(SO::split_ids(csv) == want);
    std::vector<std::string> ids;
    REQUIRE_FALSE(SO::check_form(csv, Slic3r::GUI::RemoteAccessForm::value(form, "confirm") == "1", ids).refused());
    CHECK(ids == want);
    // And they match the printer's own names, byte for byte.
    std::vector<std::string> named;
    REQUIRE_FALSE(SO::check_against(ids, "printing", state_of({ "3DBENCHY.STL_ID_0_COPY_0", "W\xC3\x9CRFEL_ID_1_COPY_0", "CUBE_ID_2_COPY_0" }), named).refused());
    CHECK(named == want);
}

// ---- the hub ----------------------------------------------------------------------------------------

TEST_CASE("Skip objects: /pair lists printer_skip_objects", "[SkipObjects][RemoteHub]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::count(f.begin(), f.end(), std::string("printer_skip_objects")) == 1);
}

TEST_CASE("Skip objects: the hub proxies GET /objects next to /control and /timelapses", "[SkipObjects][RemoteHub]")
{
    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("GET", "/api/printers/sm%3Au1-a1b2/objects"));
    CHECK(instance_api_allowed("GET", "/api/printers/host/objects"));
    CHECK(instance_api_allowed("GET", "/api/printers/01P00A000000000/objects"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/printers/host/objects"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/printers/host/objects/extra"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/printers/a%2Fb/objects"));
    // The neighbours are unchanged.
    CHECK(instance_api_allowed("POST", "/api/printers/sm%3Au1-a1b2/control"));
    CHECK(instance_api_allowed("GET", "/api/printers/host/timelapses"));
}

// ==== P1: Bambu printers, for jobs EdgeSlicer sent ===================================================
//
// The job comes from the .gcode.3mf the G-code archive kept; the fixture is made here, with the parts a
// sliced plate's file has (slice_info.config, project_settings.config and the plate's G-code, labelled
// the way GCode.cpp labels a Bambu printer's objects), and no meshes, as a print job's file has none.

namespace {

namespace SB = Slic3r::GUI::SkipObjects::Bambu;
namespace bfs = boost::filesystem;

const char* SLICE_INFO = R"(<?xml version="1.0" encoding="UTF-8"?>
<config>
  <header>
    <header_item key="X-BBL-Client-Type" value="slicer"/>
  </header>
  <plate>
    <metadata key="index" value="1"/>
    <metadata key="printer_model_id" value="BL-P001"/>
    <metadata key="label_object_enabled" value="true"/>
    <object identify_id="75" name="Cube" skipped="false" />
    <object identify_id="76" name="Cube" skipped="false" />
    <object identify_id="120" name="Benchy &amp; Co" skipped="false" />
    <filament id="1" tray_info_idx="GFA00" type="PLA" color="#FFFFFF" used_m="1.00" used_g="3.00"/>
  </plate>
</config>
)";

const char* PROJECT_SETTINGS = R"({"name": "project_settings", "printer_model": "Bambu Lab X1 Carbon",
  "printable_area": ["0x0", "256x0", "256x256", "0x256"]})";

// Cube 75 is a 20 mm square at (90..110, 90..110), cube 76 the same at x 130..150 (its last side after
// a retract), the Benchy 120 a clockwise half circle round (120, 160), r 10, through (110, 160), then a
// line to (140, 160). The extrusions outside the labels (a purge line, a prime tower) are no object's.
const char* GCODE = R"(; HEADER_BLOCK_START
; HEADER_BLOCK_END
G90
M83
G1 X10 Y10 F3000
G1 X200 Y10 E5 ; purge line
; start printing object, unique label id: 75
M624 AQAAAAAAAAA=
G1 X90 Y90 F3000
G1 X110 Y90 E1
G1 X110 Y110 E1
G1 X90 Y110 E1
G1 X90 Y90 E1
G1 X100 Y100
; stop printing object, unique label id: 75
M625
; start printing object, unique label id: 76
M624 AgAAAAAAAAA=
G1 X130 Y90
G1 X150 Y90 E1
G1 X150 Y110 E1
G1 X130 Y110 E1.0
G1 E-.8
G1 X130 Y90 E1
; stop printing object, unique label id: 76
M625
G1 X230 Y230
G1 X240 Y230 E2 ; prime tower
; start printing object, unique label id: 120
G1 X120 Y150
G2 X120 Y170 I0 J10 E2
G1 X140 Y160 E1
; stop printing object, unique label id: 120
)";

// A made-up sliced job in a fresh folder; removed when the test ends.
struct JobFile
{
    bfs::path dir, path;
    explicit JobFile(const std::string& slice_info = SLICE_INFO, const std::string& gcode = GCODE, int plate = 1)
    {
        dir  = bfs::temp_directory_path() / bfs::unique_path("skipobj-bambu-%%%%-%%%%");
        bfs::create_directories(dir);
        path = dir / "Benchy job.gcode.3mf";
        mz_zip_archive zip;
        mz_zip_zero_struct(&zip);
        REQUIRE(Slic3r::open_zip_writer(&zip, path.string()));
        auto add = [&zip](const std::string& name, const std::string& text) {
            REQUIRE(mz_zip_writer_add_mem(&zip, name.c_str(), text.data(), text.size(), MZ_DEFAULT_COMPRESSION));
        };
        add("3D/3dmodel.model", "<?xml version=\"1.0\"?><model unit=\"millimeter\"><resources/><build/></model>");
        add("Metadata/slice_info.config", slice_info);
        add("Metadata/project_settings.config", PROJECT_SETTINGS);
        add("Metadata/plate_" + std::to_string(plate) + ".gcode", gcode);
        REQUIRE(mz_zip_writer_finalize_archive(&zip));
        REQUIRE(Slic3r::close_zip_writer(&zip));
    }
    ~JobFile()
    {
        boost::system::error_code ec;
        bfs::remove(path, ec);
        bfs::remove(dir, ec);
    }
};

// An X1 Carbon printing the job: online, Part Skip in its "fun", object 76 already skipped.
SB::Push printing_x1(std::vector<int> skipped = { 76 })
{
    SB::Push p;
    p.dev_id       = "00M00A000000000";
    p.name         = "X1C";
    p.found        = true;
    p.online       = true;
    p.connected    = true;
    p.supported    = true;
    p.print_status = "RUNNING";
    p.subtask_name = "Benchy job";
    p.gcode_file   = "Benchy job.gcode.3mf";
    p.plate        = 1;
    p.skipped      = std::move(skipped);
    return p;
}

SB::ArchiveEntry record(const std::string& id, const std::string& printer, const std::string& sent_name, int plate0, long long time,
                        bool present = true)
{
    SB::ArchiveEntry e;
    e.id           = id;
    e.path         = "/archive/" + id + ".gcode.3mf";
    e.file_present = present;
    e.time         = time;
    e.json         = json{ { "printer", { { "id", printer }, { "kind", "bambu" } } }, { "sent_name", sent_name }, { "plate", plate0 } };
    return e;
}

bool near(const SO::Point& p, double x, double y) { return std::abs(p.x - x) < 0.02 && std::abs(p.y - y) < 0.02; }

void bounds(const std::vector<SO::Point>& poly, double& x0, double& y0, double& x1, double& y1)
{
    x0 = y0 = 1e9;
    x1 = y1 = -1e9;
    for (const SO::Point& p : poly) {
        x0 = std::min(x0, p.x); y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x); y1 = std::max(y1, p.y);
    }
}

} // namespace

TEST_CASE("Skip objects, Bambu: the command is Bambu Studio's skip_objects", "[SkipObjects]")
{
    CHECK(SB::skip_command({ 75, 120 }, "12").dump() == R"({"print":{"command":"skip_objects","obj_list":[75,120],"sequence_id":"12"}})");
    CHECK(SB::skip_command({ 7 }, "0").dump() == R"({"print":{"command":"skip_objects","obj_list":[7],"sequence_id":"0"}})");
    // The ids are JSON integers, never strings.
    CHECK(SB::skip_command({ 16777215 }, "1")["print"]["obj_list"][0].is_number_integer());
}

TEST_CASE("Skip objects, Bambu: the push fields", "[SkipObjects]")
{
    SECTION("fun bit 49 is Part Skip")
    {
        CHECK(SB::partskip_flag("2000000000000"));        // 1 << 49
        CHECK(SB::partskip_flag("3EFFFFFFFFFFF"));
        CHECK_FALSE(SB::partskip_flag("1FFFFFFFFFFFF"));  // every bit below it
        CHECK_FALSE(SB::partskip_flag("0"));
        CHECK_FALSE(SB::partskip_flag(""));
        CHECK_FALSE(SB::partskip_flag("zz00000000000"));
        CHECK_FALSE(SB::partskip_flag("12000000000000000")); // longer than the 64 bits "fun" carries
        CHECK(SB::partskip_flag("2000000000000") == SB::partskip_flag("2000000000000"));
        CHECK(SB::partskip_flag("6000000000000"));
        CHECK(SB::partskip_flag("2000000000000") == bool((0x2000000000000ULL >> SB::FUN_BIT_PARTSKIP) & 1));
    }
    SECTION("s_obj: the skipped identify_ids")
    {
        std::vector<int> ids = { 1 };
        CHECK_FALSE(SB::parse_s_obj(json::parse(R"({"gcode_state": "RUNNING"})"), ids));
        CHECK(ids == std::vector<int>{ 1 }); // a push without s_obj leaves the last one standing
        REQUIRE(SB::parse_s_obj(json::parse(R"({"s_obj": [75, "120", 75, -3, "x", 1.0]})"), ids));
        CHECK(ids == std::vector<int>{ 75, 120, 1 });
        REQUIRE(SB::parse_s_obj(json::parse(R"({"s_obj": []})"), ids));
        CHECK(ids.empty());
        CHECK_FALSE(SB::parse_s_obj(json::parse(R"({"s_obj": null})"), ids));
    }
    SECTION("the plate")
    {
        CHECK(SB::plate_from_push(json::parse(R"({"plate_idx": 2})")) == 2);
        CHECK(SB::plate_from_push(json::parse(R"({"plate_idx": "3"})")) == 3);
        CHECK(SB::plate_from_push(json::parse(R"({"plate_idx": 0})")) == -1);
        CHECK(SB::plate_from_push(json::parse(R"({"plate_idx": "x"})")) == -1);
        CHECK(SB::plate_from_push(json::parse(R"({})")) == -1);
        CHECK(SB::plate_from_gcode_file("/data/Metadata/plate_4.gcode") == 4);
        CHECK(SB::plate_from_gcode_file("Metadata/PLATE_12.GCODE") == 12);
        CHECK(SB::plate_from_gcode_file("Benchy job.gcode.3mf") == -1);
        CHECK(SB::plate_from_gcode_file("plate_.gcode") == -1);
    }
    SECTION("the snapshot round-trips through the row")
    {
        const SB::Push p = printing_x1({ 76, 75 });
        const SB::Push q = SB::push_from_json(SB::push_to_json(p));
        CHECK(q.dev_id == p.dev_id);
        CHECK(q.online);
        CHECK(q.supported);
        CHECK(q.print_status == "RUNNING");
        CHECK(q.subtask_name == p.subtask_name);
        CHECK(q.gcode_file == p.gcode_file);
        CHECK(q.plate == 1);
        CHECK(q.skipped == std::vector<int>{ 76, 75 });
        CHECK(SB::is_printing(q));
        SB::Push paused = q;
        paused.print_status = "PAUSE";
        CHECK(SB::is_printing(paused));
        for (const char* st : { "FINISH", "FAILED", "IDLE", "PREPARE", "SLICING", "" }) {
            paused.print_status = st;
            CHECK_FALSE(SB::is_printing(paused));
        }
    }
}

TEST_CASE("Skip objects, Bambu: slice_info, the bed and the G-code footprints", "[SkipObjects]")
{
    SECTION("slice_info: the plate's identify_ids, names and labels")
    {
        const std::vector<SB::SlicePlate> plates = SB::parse_slice_info(SLICE_INFO);
        REQUIRE(plates.size() == 1);
        CHECK(plates[0].index == 1);
        CHECK(plates[0].label_objects);
        REQUIRE(plates[0].objects.size() == 3);
        CHECK(plates[0].objects[0].identify_id == 75);
        CHECK(plates[0].objects[0].name == "Cube");
        CHECK(plates[0].objects[2].identify_id == 120);
        CHECK(plates[0].objects[2].name == "Benchy & Co");
        CHECK_FALSE(plates[0].objects[2].skipped);
        CHECK(SB::parse_slice_info("<config><plate>").empty());
        const auto off = SB::parse_slice_info(R"(<config><plate><metadata key="index" value="2"/><metadata key="label_object_enabled" value="false"/>
            <object identify_id="9" name="A" skipped="true"/><object identify_id="x" name="B"/></plate></config>)");
        REQUIRE(off.size() == 1);
        CHECK(off[0].index == 2);
        CHECK_FALSE(off[0].label_objects);
        REQUIRE(off[0].objects.size() == 1);
        CHECK(off[0].objects[0].skipped);
    }
    SECTION("the bed: the printer preset's printable_area")
    {
        const SO::Bed b = SB::bed_from_project_settings(PROJECT_SETTINGS);
        REQUIRE(b.known);
        CHECK(near(b.min, 0, 0));
        CHECK(near(b.max, 256, 256));
        CHECK_FALSE(SB::bed_from_project_settings("{}").known);
        CHECK_FALSE(SB::bed_from_project_settings("not json").known);
        CHECK(SB::bed_from_project_settings(R"({"printable_area": ["0x0", "350x0", "350x320", "0x320"]})").max.y == 320.0);
    }
    SECTION("footprints: the hull of each object's extrusions, nothing outside the labels")
    {
        const auto f = SB::footprints_of_gcode(GCODE);
        REQUIRE(f.size() == 3);
        double x0, y0, x1, y1;
        bounds(f.at(75), x0, y0, x1, y1);
        CHECK((x0 == 90 && y0 == 90 && x1 == 110 && y1 == 110));
        CHECK(f.at(75).size() == 4);
        bounds(f.at(76), x0, y0, x1, y1);
        CHECK((x0 == 130 && y0 == 90 && x1 == 150 && y1 == 110));
        bounds(f.at(120), x0, y0, x1, y1);
        CHECK(std::abs(x0 - 110) < 0.1); // the arc's far side, as its points reach it
        CHECK((y0 == 150 && x1 == 140 && y1 == 170));
    }
    SECTION("footprints: relative moves, absolute E, G92, chunks split anywhere")
    {
        const std::string g = "G91\nM82\n; start printing object, unique label id: 5\nG1 X10 Y10 E1\nG1 X10 E2\nG1 Y10 E1.5\n"
                              "G92 E0\nG1 X-20 E1\n; stop printing object, unique label id: 5\nG1 X100 Y100 E9\n";
        SB::Footprints f;
        for (size_t i = 0; i < g.size(); i += 3) f.feed(g.data() + i, std::min<size_t>(3, g.size() - i));
        f.finish();
        const auto h = f.hulls();
        REQUIRE(h.size() == 1);
        double x0, y0, x1, y1;
        bounds(h.at(5), x0, y0, x1, y1);
        // (0,0)->(10,10)->(20,10) extrude; E 1.5 after 2 is a retract, a move to (20,20); after
        // G92 E0, E1 extrudes (20,20)->(0,20). The last move is outside the labels.
        CHECK((x0 == 0 && y0 == 0 && x1 == 20 && y1 == 20));
    }
}

TEST_CASE("Skip objects, Bambu: the archived job", "[SkipObjects]")
{
    JobFile f;
    SECTION("names, identify_ids, the bed and the outlines")
    {
        const SB::Job job = SB::load_job(f.path.string(), 1, true);
        REQUIRE(job.error.empty());
        CHECK(job.plate == 1);
        CHECK(job.label_objects);
        REQUIRE(job.objects.size() == 3);
        CHECK(job.bed.known);
        REQUIRE(job.has_footprints);
        CHECK(job.footprints.size() == 3);
        // A row needs no outlines: the G-code is left alone.
        const SB::Job light = SB::load_job(f.path.string(), 1, false);
        CHECK(light.error.empty());
        CHECK_FALSE(light.has_footprints);
        CHECK(light.objects.size() == 3);
        // Plate unknown: the file's only plate.
        CHECK(SB::load_job(f.path.string(), -1, false).plate == 1);
    }
    SECTION("a plate the file does not hold, or no file")
    {
        CHECK(SB::load_job(f.path.string(), 2, false).error == SB::Msg::JOB_UNREADABLE);
        CHECK(SB::load_job((f.dir / "missing.gcode.3mf").string(), 1, false).error == SB::Msg::JOB_UNREADABLE);
    }
    SECTION("/objects for a printing X1 Carbon has the fixture's keys and types")
    {
        const SB::Job job = SB::load_job(f.path.string(), 1, true);
        const json    who = json{ { "id", "00M00A000000000" }, { "name", "X1C" }, { "kind", "bambu" } };
        const auto    a   = SB::objects_answer(who, printing_x1(), &job);
        REQUIRE(a.status == 200);
        CHECK(shape_diff(a.body, fixture("objects_printing.json")) == "");
        CHECK(a.body["source"] == "bambu");
        CHECK(a.body["printing"] == true);
        CHECK(a.body["can_skip"] == true);
        CHECK(a.body["bed"] == json::parse(R"({"min": [0.0, 0.0], "max": [256.0, 256.0]})"));
        const json& o = a.body["objects"];
        REQUIRE(o.size() == 3);
        CHECK(o[0]["id"] == "75");
        CHECK(o[0]["name"] == "Cube");
        CHECK(o[1]["id"] == "76");
        CHECK(o[1]["name"] == "Cube (2)");
        CHECK(o[2]["name"] == "Benchy & Co");
        CHECK(o[0]["skipped"] == false);
        CHECK(o[1]["skipped"] == true);
        for (const json& x : o) CHECK(x["current"] == false);
        CHECK(o[0]["center"] == json::array({ 100.0, 100.0 }));
        CHECK(o[0]["polygon"].size() == 4);
        CHECK(o[2]["center"][1] == 160.0);
    }
    SECTION("the row")
    {
        const SB::Job job = SB::load_job(f.path.string(), 1, false);
        const json    row = SB::row_json(printing_x1(), &job);
        CHECK(row == json::parse(R"({"available": true, "total": 3, "skipped": 1})"));
        CHECK(shape_diff(row, fixture("printers_rows.json")["printing_u1"]["skip_objects"]) == "");
        // An s_obj id this job does not have counts for nothing.
        CHECK(SB::row_json(printing_x1({ 76, 999 }), &job)["skipped"] == 1);
    }
    SECTION("without footprints the objects still list, with no outline")
    {
        const SB::Job job = SB::load_job(f.path.string(), 1, false);
        const auto    a   = SB::objects_answer(json{ { "id", "x" }, { "name", "x" }, { "kind", "bambu" } }, printing_x1(), &job);
        REQUIRE(a.status == 200);
        const json want = fixture("objects_no_outlines.json");
        json       top  = a.body;
        top["objects"]  = json::array({ a.body["objects"][0] });
        json wtop       = want;
        wtop["objects"] = json::array({ want["objects"][1] }); // the fixture's object with no centre
        CHECK(shape_diff(top, wtop) == "");
        CHECK(a.body["objects"][0]["center"].is_null());
        CHECK(a.body["objects"][0]["polygon"].empty());
    }
}

TEST_CASE("Skip objects, Bambu: matching the running job to an archived send", "[SkipObjects]")
{
    const SB::Push p = printing_x1();
    SECTION("by the print's name, newest first")
    {
        const std::vector<SB::ArchiveEntry> recs = { record("old", p.dev_id, "Benchy job.gcode.3mf", 0, 100),
                                                     record("new", p.dev_id, "Benchy job.gcode.3mf", 0, 200),
                                                     record("other", p.dev_id, "Cube job.gcode.3mf", 0, 300) };
        REQUIRE(SB::match_record(p, recs) == 1);
        CHECK(SB::record_plate(p, recs[1]) == 1);
    }
    SECTION("subtask_name alone, gcode_file alone, case and extension aside")
    {
        SB::Push q = p;
        q.gcode_file = "";
        q.subtask_name = "BENCHY JOB";
        CHECK(SB::match_record(q, { record("a", p.dev_id, "Benchy job.gcode.3mf", 0, 1) }) == 0);
        q.subtask_name = "";
        q.gcode_file   = "/sdcard/Benchy job.3mf";
        CHECK(SB::match_record(q, { record("a", p.dev_id, "Benchy job.gcode.3mf", 0, 1) }) == 0);
        // A gcode_file naming only the plate's G-code names no job.
        q.gcode_file = "/data/Metadata/plate_1.gcode";
        CHECK(SB::match_record(q, { record("a", p.dev_id, "plate_1.gcode.3mf", 0, 1) }) == -1);
    }
    SECTION("never another printer's send, a file that is gone, or another plate")
    {
        CHECK(SB::match_record(p, { record("a", "01P00A000000000", "Benchy job.gcode.3mf", 0, 1) }) == -1);
        CHECK(SB::match_record(p, { record("a", p.dev_id, "Benchy job.gcode.3mf", 0, 1, false) }) == -1);
        CHECK(SB::match_record(p, { record("a", p.dev_id, "Benchy job.gcode.3mf", 1, 1) }) == -1); // plate 2
        SB::Push unknown_plate = p;
        unknown_plate.plate = -1;
        CHECK(SB::match_record(unknown_plate, { record("a", p.dev_id, "Benchy job.gcode.3mf", 1, 1) }) == 0);
        SB::Push nameless = p;
        nameless.subtask_name = nameless.gcode_file = "";
        CHECK(SB::match_record(nameless, { record("a", p.dev_id, "", 0, 1) }) == -1);
    }
    SECTION("a reprint from the phone to this printer counts, with its own plate")
    {
        SB::ArchiveEntry r = record("a", "01P00A000000000", "Benchy job.gcode.3mf", 0, 1);
        r.json["reprints"] = json::array({ { { "time", 50 }, { "printer", { { "id", p.dev_id } } }, { "plate", 1 } } });
        REQUIRE(SB::match_record(p, { r }) == 0);
        CHECK(SB::record_plate(p, r) == 1);
        r.json["reprints"][0]["plate"] = 3;
        CHECK(SB::match_record(p, { r }) == -1);
    }
    SECTION("copies are named in the file's order")
    {
        CHECK(SB::copy_names({ "Cube", "Benchy", "Cube", " Cube ", "" }) ==
              std::vector<std::string>{ "Cube", "Benchy", "Cube (2)", "Cube (3)", "" });
    }
}

TEST_CASE("Skip objects, Bambu: every refusal", "[SkipObjects]")
{
    JobFile       f;
    const SB::Job job = SB::load_job(f.path.string(), 1, false);
    REQUIRE(job.error.empty());
    std::vector<int> out;
    auto code = [](const SO::Refusal& r) { return r.refused() ? r.code + " " + std::to_string(r.status) : std::string("ok"); };
    auto row  = [](const SB::Push& p, const SB::Job* j = nullptr) { return SB::row_json(p, j); };

    SECTION("offline")
    {
        SB::Push p = printing_x1();
        p.online   = false;
        CHECK(code(SB::check_against({ "75" }, p, &job, out)) == "offline 409");
        CHECK(row(p, &job) == SO::unavailable_json("offline", SO::Msg::OFFLINE));
        CHECK(SB::objects_answer(json::object(), p, &job).status == 409);
    }
    SECTION("not_printing: a 409 for the skip, a 200 with can_skip false for /objects")
    {
        SB::Push p     = printing_x1();
        p.print_status = "FINISH";
        CHECK(code(SB::check_against({ "75" }, p, &job, out)) == "not_printing 409");
        CHECK(row(p, &job)["reason"] == "not_printing");
        const auto a = SB::objects_answer(json{ { "id", "x" }, { "name", "x" }, { "kind", "bambu" } }, p, &job);
        REQUIRE(a.status == 200);
        CHECK(a.body["can_skip"] == false);
        CHECK(a.body["reason"] == "not_printing");
        CHECK(a.body["message"] == SO::Msg::NOT_PRINTING);
        CHECK(a.body["objects"].size() == 3);
        CHECK(SB::objects_answer(json::object(), p, nullptr).body["objects"].empty());
    }
    SECTION("unsupported: the firmware does not report Part Skip")
    {
        SB::Push p  = printing_x1();
        p.supported = false;
        const SO::Refusal r = SB::refusal(p, &job);
        CHECK(code(r) == "unsupported 501");
        CHECK(r.message == SB::Msg::UNSUPPORTED);
        CHECK(row(p, &job) == SO::unavailable_json("unsupported", SB::Msg::UNSUPPORTED));
        CHECK(SB::objects_answer(json::object(), p, &job).status == 501);
    }
    SECTION("not_from_edgeslicer: no send EdgeSlicer made matched")
    {
        const SB::Push    p = printing_x1();
        const SO::Refusal r = SB::check_against({ "75" }, p, nullptr, out);
        CHECK(code(r) == "not_from_edgeslicer 409");
        CHECK(r.message == "Skipping objects on this Bambu printer works for prints sent from EdgeSlicer.");
        CHECK(row(p) == SO::unavailable_json("not_from_edgeslicer", SB::Msg::NOT_FROM_EDGESLICER));
        const auto a = SB::objects_answer(json::object(), p, nullptr);
        CHECK(a.status == 409);
        CHECK(shape_diff(a.body, fixture("objects_labels_off.json")) == "");
        CHECK(a.body == json::parse(R"({"error": "not_from_edgeslicer", "code": 409, "message": "Skipping objects on this Bambu printer works for prints sent from EdgeSlicer."})"));
    }
    SECTION("labels_off: the plate was sliced without labels, or has no objects")
    {
        JobFile           off(std::string(SLICE_INFO).replace(std::string(SLICE_INFO).find("value=\"true\""), 12, "value=\"false\""));
        const SB::Job     j = SB::load_job(off.path.string(), 1, false);
        REQUIRE(j.error.empty());
        CHECK_FALSE(j.label_objects);
        CHECK(code(SB::check_against({ "75" }, printing_x1(), &j, out)) == "labels_off 409");
        CHECK(row(printing_x1(), &j) == SO::unavailable_json("labels_off", SO::Msg::LABELS_OFF));
        const auto a = SB::objects_answer(json::object(), printing_x1(), &j);
        CHECK(a.status == 409);
        CHECK(a.body == fixture("objects_labels_off.json"));
    }
    SECTION("unsupported: more than 64 objects on the plate")
    {
        SB::Job many = job;
        many.objects.clear();
        for (int i = 0; i < 65; ++i) many.objects.push_back({ 1000 + i, "Part", false });
        const SO::Refusal r = SB::refusal(printing_x1({}), &many);
        CHECK(code(r) == "unsupported 501");
        CHECK(r.message == SB::Msg::TOO_MANY);
        many.objects.pop_back();
        CHECK_FALSE(SB::refusal(printing_x1({}), &many).refused());
    }
    SECTION("a file that cannot be read")
    {
        SB::Job bad;
        bad.error = SB::Msg::JOB_UNREADABLE;
        CHECK(code(SB::refusal(printing_x1(), &bad)) == "printer_error 502");
        CHECK(row(printing_x1(), &bad) == SO::unavailable_json("not_from_edgeslicer", SB::Msg::JOB_UNREADABLE));
    }
    SECTION("unknown_object, already_skipped, would_skip_all")
    {
        const SB::Push p = printing_x1(); // 76 is skipped
        CHECK(code(SB::check_against({ "77" }, p, &job, out)) == "unknown_object 409");
        CHECK(code(SB::check_against({ "Cube" }, p, &job, out)) == "unknown_object 409");
        const SO::Refusal again = SB::check_against({ "75", "76" }, p, &job, out);
        CHECK(code(again) == "already_skipped 409");
        CHECK(again.message == "Object 76 is already skipped.");
        const SO::Refusal all = SB::check_against({ "75", "120" }, p, &job, out);
        CHECK(code(all) == "would_skip_all 400");
        CHECK(all.message == SO::Msg::WOULD_SKIP_ALL);
        CHECK(out.empty());
        // The file's own skipped="true" counts as skipped too.
        SB::Job marked = job;
        marked.objects[0].skipped = true;
        CHECK(code(SB::check_against({ "75" }, printing_x1({}), &marked, out)) == "already_skipped 409");
    }
    SECTION("bad_ids and confirm come first, as for Moonraker")
    {
        std::vector<std::string> ids;
        CHECK(code(SO::check_form("", true, ids)) == "bad_ids 400");
        CHECK(code(SO::check_form("75", false, ids)) == "confirm 400");
    }
    SECTION("what goes out: the identify_ids, request order")
    {
        REQUIRE_FALSE(SB::check_against({ "120" }, printing_x1(), &job, out).refused());
        CHECK(out == std::vector<int>{ 120 });
        REQUIRE_FALSE(SB::check_against({ "120", "75" }, printing_x1({}), &job, out).refused());
        CHECK(out == std::vector<int>{ 120, 75 });
        CHECK(SB::skip_command(out, "3")["print"]["obj_list"] == json::array({ 120, 75 }));
        // Paused counts as printing.
        SB::Push paused     = printing_x1();
        paused.print_status = "PAUSE";
        CHECK_FALSE(SB::check_against({ "120" }, paused, &job, out).refused());
    }
}

// ==== the skip index ===============================================================================

namespace {

// A skip index root of the test's own, in the temp folder; never the real data dir.
struct IndexRoot
{
    bfs::path dir;
    IndexRoot()
    {
        dir = bfs::temp_directory_path() / bfs::unique_path("skipobj-index-%%%%-%%%%");
        bfs::create_directories(dir);
    }
    ~IndexRoot()
    {
        boost::system::error_code ec;
        bfs::remove_all(dir, ec);
    }
    std::string str() const { return dir.string(); }
    size_t      files() const
    {
        size_t n = 0;
        for (bfs::recursive_directory_iterator it(dir), end; it != end; ++it)
            if (bfs::is_regular_file(it->path())) ++n;
        return n;
    }
};

long long now_s() { return (long long) std::time(nullptr); }

SB::IndexEntry indexed(const JobFile& f, long long time, const std::string& dev = "00M00A000000000")
{
    SB::IndexEntry e;
    std::string    error;
    REQUIRE(SB::build_index(f.path.string(), dev, "Benchy job.gcode.3mf", 1, time, e, error));
    return e;
}

// A small entry with no file behind it, for matching and pruning.
SB::IndexEntry entry(const std::string& dev, const std::string& sent_name, int plate, long long time)
{
    SB::IndexEntry e;
    e.dev_id            = dev;
    e.sent_name         = sent_name;
    e.file              = sent_name;
    e.plate             = plate;
    e.time              = time;
    e.job.plate         = plate;
    e.job.label_objects = true;
    e.job.objects       = { { 1, "Part", false } };
    e.job.display_names = true;
    return e;
}

} // namespace

TEST_CASE("Skip objects, Bambu: the skip index is built from the sent 3MF", "[SkipObjects]")
{
    JobFile              f;
    const long long      t = now_s();
    const SB::IndexEntry e = indexed(f, t);
    CHECK(e.dev_id == "00M00A000000000");
    CHECK(e.sent_name == "Benchy job.gcode.3mf");
    CHECK(e.file == "Benchy job.gcode.3mf");
    CHECK(e.plate == 1);
    CHECK(e.time == t);
    CHECK(e.job.error.empty());
    CHECK(e.job.label_objects);
    CHECK(e.job.bed.known);
    CHECK(e.job.has_footprints);
    CHECK(e.job.display_names);
    REQUIRE(e.job.objects.size() == 3);
    CHECK(e.job.objects[0].identify_id == 75);
    CHECK(e.job.objects[0].name == "Cube");
    CHECK(e.job.objects[1].name == "Cube (2)");
    CHECK(e.job.objects[2].name == "Benchy & Co");
    CHECK(e.job.footprints.size() == 3);

    const json j = SB::index_json(e);
    for (const char* k : { "version", "dev_id", "sent_name", "file", "plate", "time", "label_object_enabled", "bed", "objects", "skipped" })
        CHECK(j.contains(k));
    CHECK(j["objects"][1].contains("polygon"));
    CHECK(j["objects"][1]["identify_id"] == 76);
    CHECK(j["skipped"] == json::array());
    CHECK(j.dump().size() < 8192); // a few KB

    SECTION("a plate number the file holds under its own number is still that plate")
    {
        SB::IndexEntry o;
        std::string    error;
        REQUIRE(SB::build_index(f.path.string(), "00M00A000000000", "Benchy job.gcode.3mf", 3, t, o, error));
        CHECK(o.plate == 1);
        CHECK(o.job.objects.size() == 3);
    }
    SECTION("no file, a file that is not a 3MF, no printer")
    {
        SB::IndexEntry o;
        std::string    error;
        CHECK_FALSE(SB::build_index((f.dir / "missing.gcode.3mf").string(), "00M00A000000000", "x", 1, t, o, error));
        CHECK_FALSE(error.empty());
        const bfs::path junk = f.dir / "junk.gcode.3mf";
        {
            boost::nowide::ofstream out(junk.string().c_str(), std::ios::binary);
            out << "not a zip";
        }
        CHECK_FALSE(SB::build_index(junk.string(), "00M00A000000000", "x", 1, t, o, error));
        CHECK_FALSE(SB::build_index(f.path.string(), "", "x", 1, t, o, error));
        boost::system::error_code ec;
        bfs::remove(junk, ec);
    }
}

TEST_CASE("Skip objects, Bambu: the skip index round-trips and answers /objects", "[SkipObjects]")
{
    JobFile         f;
    IndexRoot       root;
    const long long t = now_s();
    SB::IndexEntry  e = indexed(f, t);
    std::string     error;
    REQUIRE(SB::write_index(root.str(), e, error));
    REQUIRE(e.id.rfind(std::to_string(t) + "_", 0) == 0);
    CHECK(bfs::is_regular_file(root.dir / "00M00A000000000" / (e.id + ".json")));

    const std::vector<SB::IndexEntry> back = SB::read_index(root.str(), "00M00A000000000");
    REQUIRE(back.size() == 1);
    const SB::IndexEntry& r = back[0];
    CHECK(r.id == e.id);
    CHECK(SB::index_json(r) == SB::index_json(e));
    CHECK(r.job.display_names);
    CHECK(SB::read_index(root.str(), "01P00A000000000").empty());

    SECTION("/objects and the row from the entry are those from the file")
    {
        const SB::Job job = SB::load_job(f.path.string(), 1, true);
        const json    who = json{ { "id", "00M00A000000000" }, { "name", "X1C" }, { "kind", "bambu" } };
        const auto    a   = SB::objects_answer(who, printing_x1(), &r.job);
        REQUIRE(a.status == 200);
        CHECK(a.body == SB::objects_answer(who, printing_x1(), &job).body);
        CHECK(shape_diff(a.body, fixture("objects_printing.json")) == "");
        CHECK(a.body["objects"][1]["name"] == "Cube (2)");
        CHECK(a.body["objects"][1]["skipped"] == true);
        CHECK(SB::row_json(printing_x1(), &r.job) == SB::row_json(printing_x1(), &job));
    }
    SECTION("the file's own skipped ids")
    {
        SB::IndexEntry m = e;
        m.job.objects[2].skipped = true;
        CHECK(SB::index_json(m)["skipped"] == json::array({ 120 }));
        SB::IndexEntry o;
        REQUIRE(SB::index_from_json(SB::index_json(m), o));
        CHECK(o.job.objects[2].skipped);
        CHECK_FALSE(o.job.objects[0].skipped);
    }
    SECTION("what is not an entry")
    {
        SB::IndexEntry o;
        json           j = SB::index_json(e);
        json           v = j;
        v["version"]     = 2;
        CHECK_FALSE(SB::index_from_json(v, o));
        json d = j;
        d.erase("dev_id");
        CHECK_FALSE(SB::index_from_json(d, o));
        json n     = j;
        n["objects"] = "x";
        CHECK_FALSE(SB::index_from_json(n, o));
        CHECK_FALSE(SB::index_from_json(json::array(), o));
        // A file that does not parse is left out of the listing.
        {
            boost::nowide::ofstream out((root.dir / "00M00A000000000" / "1_bad.json").string().c_str(), std::ios::binary);
            out << "{";
        }
        CHECK(SB::read_index(root.str(), "00M00A000000000").size() == 1);
    }
    SECTION("the folder name")
    {
        CHECK(SB::index_dir_name("00M00A000000000") == "00M00A000000000");
        CHECK(SB::index_dir_name("a/b\\c") == "a_b_c");
        CHECK(SB::index_dir_name("..") == "");
        CHECK(SB::index_dir_name("") == "");
    }
}

TEST_CASE("Skip objects, Bambu: the skip index is pruned by age and by count", "[SkipObjects]")
{
    IndexRoot       root;
    const long long t = now_s();
    std::string     error;
    SECTION("an entry older than 7 days goes when one is written")
    {
        SB::IndexEntry old = entry("A1", "Old.gcode.3mf", 1, t - SB::INDEX_MAX_AGE_S - 60);
        REQUIRE(SB::write_index(root.str(), old, error));
        SB::IndexEntry fresh = entry("A1", "New.gcode.3mf", 1, t);
        REQUIRE(SB::write_index(root.str(), fresh, error));
        const auto left = SB::read_index(root.str(), "A1");
        REQUIRE(left.size() == 1);
        CHECK(left[0].sent_name == "New.gcode.3mf");
        // And everything once it is all old.
        CHECK(SB::prune_index(root.str(), t + SB::INDEX_MAX_AGE_S + 60) == 1);
        CHECK(root.files() == 0);
    }
    SECTION("at most max_entries across all printers, the newest kept")
    {
        for (int i = 0; i < 6; ++i) {
            SB::IndexEntry a = entry("A1", "P" + std::to_string(i) + ".gcode.3mf", 1, t - 100 + i * 2);
            SB::IndexEntry b = entry("B2", "Q" + std::to_string(i) + ".gcode.3mf", 1, t - 99 + i * 2);
            REQUIRE(SB::write_index(root.str(), a, error));
            REQUIRE(SB::write_index(root.str(), b, error));
        }
        CHECK(root.files() == 12);
        CHECK(SB::prune_index(root.str(), t, SB::INDEX_MAX_AGE_S, 5) == 7);
        const auto a = SB::read_index(root.str(), "A1");
        const auto b = SB::read_index(root.str(), "B2");
        CHECK(a.size() + b.size() == 5);
        REQUIRE(b.size() == 3);
        CHECK(b[0].sent_name == "Q5.gcode.3mf"); // newest first
        CHECK(a.size() == 2);
    }
    SECTION("write_index keeps INDEX_MAX_ENTRIES")
    {
        for (size_t i = 0; i < SB::INDEX_MAX_ENTRIES + 5; ++i) {
            SB::IndexEntry e = entry("A1", "P" + std::to_string(i) + ".gcode.3mf", 1, t - 1000 + (long long) i);
            REQUIRE(SB::write_index(root.str(), e, error));
        }
        const auto left = SB::read_index(root.str(), "A1");
        CHECK(left.size() == SB::INDEX_MAX_ENTRIES);
        CHECK(root.files() == SB::INDEX_MAX_ENTRIES);
        CHECK(left.back().sent_name == "P5.gcode.3mf"); // the five oldest went
    }
}

TEST_CASE("Skip objects, Bambu: the skip index is matched before the archive", "[SkipObjects]")
{
    IndexRoot      root;
    const SB::Push p = printing_x1();
    std::string    error;
    int            archive_reads = 0;
    auto           archive       = [&archive_reads, &p]() {
        ++archive_reads;
        return std::vector<SB::ArchiveEntry>{ record("rec", p.dev_id, "Benchy job.gcode.3mf", 0, 100) };
    };

    SECTION("match_index: name and case aside, newest first, the plate, never another printer")
    {
        const std::vector<SB::IndexEntry> es = { entry(p.dev_id, "BENCHY JOB.gcode.3mf", 1, 300), entry(p.dev_id, "Benchy job.gcode.3mf", 1, 200),
                                                 entry(p.dev_id, "Cube.gcode.3mf", 1, 400), entry("01P00A000000000", "Benchy job.gcode.3mf", 1, 500) };
        CHECK(SB::match_index(p, es) == 0);
        SB::Push plate2 = p;
        plate2.plate    = 2;
        CHECK(SB::match_index(plate2, es) == -1);
        SB::Push unknown = p;
        unknown.plate    = -1;
        CHECK(SB::match_index(unknown, es) == 0);
        SB::Push nameless = p;
        nameless.subtask_name = "";
        nameless.gcode_file   = "/data/Metadata/plate_1.gcode";
        CHECK(SB::match_index(nameless, es) == -1);
    }
    SECTION("an index hit is answered from the index; the archive is not read")
    {
        SB::IndexEntry e = entry(p.dev_id, "Benchy job.gcode.3mf", 1, now_s());
        REQUIRE(SB::write_index(root.str(), e, error));
        const SB::JobLookup l = SB::lookup_job(p, root.str(), archive);
        CHECK(l.source == SB::JobLookup::Source::Index);
        CHECK(l.id == e.id);
        CHECK(l.job.objects.size() == 1);
        CHECK(archive_reads == 0);
    }
    SECTION("no index entry: the archive record")
    {
        const SB::JobLookup l = SB::lookup_job(p, root.str(), archive);
        CHECK(l.source == SB::JobLookup::Source::Archive);
        CHECK(l.id == "rec");
        CHECK(l.path == "/archive/rec.gcode.3mf");
        CHECK(l.plate == 1);
        CHECK(archive_reads == 1);
    }
    SECTION("an index entry for another plate falls back to the archive")
    {
        SB::IndexEntry e = entry(p.dev_id, "Benchy job.gcode.3mf", 2, now_s());
        REQUIRE(SB::write_index(root.str(), e, error));
        CHECK(SB::lookup_job(p, root.str(), archive).source == SB::JobLookup::Source::Archive);
    }
    SECTION("neither: nothing, and so not_from_edgeslicer")
    {
        SB::Push other     = p;
        other.subtask_name = other.gcode_file = "Other";
        const SB::JobLookup l = SB::lookup_job(other, root.str(), archive);
        CHECK(l.source == SB::JobLookup::Source::None);
        CHECK(SB::row_json(other, nullptr) == SO::unavailable_json("not_from_edgeslicer", SB::Msg::NOT_FROM_EDGESLICER));
        // No archive at all, an index root that is not there.
        CHECK(SB::lookup_job(p, (root.dir / "none").string(), nullptr).source == SB::JobLookup::Source::None);
    }
}

TEST_CASE("Skip objects, Bambu: indexing a send never fails it", "[SkipObjects]")
{
    IndexRoot       root;
    const long long t = now_s();
    SECTION("the synchronous core: a missing or bad file, no printer, no root")
    {
        JobFile f;
        bool    ok = true;
        CHECK_NOTHROW(ok = SB::record_send_now(root.str(), "00M00A000000000", (f.dir / "missing.gcode.3mf").string(), "x", 1, t));
        CHECK_FALSE(ok);
        CHECK_NOTHROW(ok = SB::record_send_now(root.str(), "", f.path.string(), "x", 1, t));
        CHECK_FALSE(ok);
        CHECK_NOTHROW(ok = SB::record_send_now("", "00M00A000000000", f.path.string(), "x", 1, t));
        CHECK_FALSE(ok);
        CHECK(root.files() == 0);
        CHECK(SB::record_send_now(root.str(), "00M00A000000000", f.path.string(), "Benchy job.gcode.3mf", 1, t));
        CHECK(root.files() == 1);
    }
    SECTION("record_send returns at once and throws nothing, whatever it is given")
    {
        CHECK_NOTHROW(SB::record_send("00M00A000000000", (root.dir / "missing.gcode.3mf").string(), "x", 1, root.str()));
        CHECK_NOTHROW(SB::record_send("", "whatever", "x", 1, root.str()));
        CHECK_NOTHROW(SB::record_send("00M00A000000000", "", "x", 1, root.str()));
        CHECK(root.files() == 0);
    }
    SECTION("record_send works on a copy: the sender may delete its file straight away")
    {
        std::string sent_file;
        {
            JobFile f;
            sent_file = f.path.filename().string();
            CHECK_NOTHROW(SB::record_send("00M00A000000000", f.path.string(), "Benchy job.gcode.3mf", 1, root.str()));
        } // the file is gone here
        REQUIRE(SB::wait_for_pending(std::chrono::seconds(20)));
        const std::vector<SB::IndexEntry> got = SB::read_index(root.str(), "00M00A000000000");
        REQUIRE(got.size() == 1);
        CHECK(got[0].file == sent_file);
        CHECK(got[0].sent_name == "Benchy job.gcode.3mf");
        CHECK(got[0].job.objects.size() == 3);
        CHECK(got[0].job.has_footprints);
    }
}

TEST_CASE("Skip objects, Bambu: the indexing threads are waited for at exit", "[SkipObjects]")
{
    using clock = std::chrono::steady_clock;
    SECTION("nothing running: the wait returns at once, within its bound")
    {
        REQUIRE(SB::wait_for_pending(std::chrono::seconds(20))); // whatever an earlier test left
        CHECK(SB::pending_count() == 0);
        const auto t0 = clock::now();
        CHECK(SB::wait_for_pending(std::chrono::milliseconds(300)));
        CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count() < 300);
    }
    SECTION("record_send, then wait_for_pending: the entry is written and nothing is pending")
    {
        IndexRoot root;
        {
            JobFile f;
            SB::record_send("00M00A000000000", f.path.string(), "Benchy job.gcode.3mf", 1, root.str());
        }
        const auto t0 = clock::now();
        REQUIRE(SB::wait_for_pending(std::chrono::seconds(20)));
        CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count() < 20000);
        CHECK(SB::pending_count() == 0);
        const std::vector<SB::IndexEntry> got = SB::read_index(root.str(), "00M00A000000000");
        REQUIRE(got.size() == 1);
        CHECK(got[0].job.objects.size() == 3);
        CHECK(root.files() == 1);
    }
}
