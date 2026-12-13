// Skip objects v1 (P0, Moonraker printers): the hub half of the contract in
// ~/edgebuild-mac/handoff/skip_objects_v1_contract.md. The fixtures in skip_objects_v1/ are the
// contract's own, copied byte for byte; the app decodes the same files, so the JSON built here must
// match their keys and types (and, for the inputs they were written from, their values).

#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/SkipObjects.hpp"

#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <sstream>
#include <string>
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
