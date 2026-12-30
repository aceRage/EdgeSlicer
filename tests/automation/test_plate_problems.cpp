#include <catch2/catch.hpp>

// Edge (mcp gaps PR-17): what plate_list and plate_slice tell of a plate's problems (Operations/PlateProblems.hpp) and
// how a reply writes them (Mcp/ProblemText.hpp).

#include "slic3r/GUI/Mcp/ProblemText.hpp"
#include "slic3r/GUI/Operations/PlateProblems.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

Ops::PlateProblem warning(const std::string& text, Ops::ProblemTarget target = {}) { return {false, text, std::move(target)}; }

// Objects 100 (index 0, instances 7 and 8) and 200 (index 1).
std::optional<NamedObject> lookup(std::size_t object, std::size_t instance)
{
    if (object == 100)
        return NamedObject{0, "Cube", instance == 7 ? 0 : instance == 8 ? 1 : -1};
    if (object == 200)
        return NamedObject{1, "Cone", -1};
    return std::nullopt;
}

} // namespace

TEST_CASE("a validation replaces what the one before it said, and keeps the app's own checks", "[Operations][PlateProblems]")
{
    Ops::PlateProblems plate;
    CHECK_FALSE(plate.checked());
    CHECK_FALSE(plate.blocker());

    plate.set_check("cold_plate", warning("Too cold"));
    plate.set_validation({true, "Too wide", {{100}, 0, "line_width"}}, {warning("Fast"), warning("")}, 5);
    CHECK(plate.checked());
    CHECK(plate.revision() == 5);
    REQUIRE(plate.validation_error());
    CHECK(plate.validation_error()->error);
    REQUIRE(plate.validation_warnings().size() == 1); // a warning without a text is none
    REQUIRE(plate.blocker());
    CHECK(plate.blocker()->target.setting == "line_width");

    plate.set_validation({true, "", {}}, {}, 6);
    CHECK_FALSE(plate.validation_error());
    CHECK(plate.validation_warnings().empty());
    CHECK_FALSE(plate.blocker()); // the check left is a warning
    REQUIRE(plate.checks().size() == 1);

    plate.set_check("cold_plate", {});
    CHECK(plate.checks().empty());
}

TEST_CASE("the app's own checks give their errors first, and block when the validation does not", "[Operations][PlateProblems]")
{
    Ops::PlateProblems plate;
    plate.set_check("filament_temperatures", warning("Mixed"));
    plate.set_check("flow_ratio", {true, "Flow is zero", {}});
    REQUIRE(plate.checks().size() == 2);
    CHECK(plate.checks().front().text == "Flow is zero");
    REQUIRE(plate.blocker());
    CHECK(plate.blocker()->text == "Flow is zero");
    plate.set_check("flow_ratio", {true, "Flow is still zero", {}});
    CHECK(plate.checks().size() == 2);
    CHECK(plate.blocker()->text == "Flow is still zero");
}

TEST_CASE("a slice error goes with the next run, and an empty plate has nothing to say", "[Operations][PlateProblems]")
{
    Ops::PlateProblems plate;
    plate.confirm(3); // never checked: stays so
    CHECK_FALSE(plate.checked());
    plate.set_slice_error({false, "Empty first layer", {{100}}});
    REQUIRE(plate.slice_error());
    CHECK(plate.slice_error()->error);
    plate.clear_slice_error();
    CHECK_FALSE(plate.slice_error());

    plate.set_validation({true, "Too wide", {}}, {warning("Fast")}, 5);
    plate.confirm(8);
    CHECK(plate.revision() == 8);
    plate.set_check("flow_ratio", {true, "Flow is zero", {}});
    plate.set_slice_error({true, "Empty first layer", {}});
    plate.clear(9);
    CHECK(plate.checked());
    CHECK(plate.revision() == 9);
    CHECK_FALSE(plate.blocker());
    CHECK_FALSE(plate.slice_error());
    CHECK(plate.validation_warnings().empty());
}

TEST_CASE("a problem names its objects as object_list does, and its setting by its key", "[Mcp][PlateProblems]")
{
    CHECK(target_json({}, lookup) == json::object());
    CHECK(target_json({{100, 200}, 0, "line_width"}, lookup) ==
          json::parse(R"({"objects": [{"index": 0, "name": "Cube"}, {"index": 1, "name": "Cone"}], "setting": "line_width"})"));
    CHECK(target_json({{100}, 8, ""}, lookup) == json::parse(R"({"objects": [{"index": 0, "name": "Cube", "instance": 1}]})"));
    // Deleted since, or named twice.
    CHECK(target_json({{300}, 0, ""}, lookup) == json::object());
    CHECK(target_json({{100, 100}, 0, ""}, lookup)["objects"].size() == 1);
    // One nozzle's own process.
    CHECK(target_json({{}, 0, "outer_wall_line_width@T2"}, lookup) == json::parse(R"({"setting": "outer_wall_line_width", "nozzle": 2})"));
    CHECK(setting_name("a@Tx").key == "a@Tx");
    CHECK(setting_name("a@T").key == "a@T");
    CHECK(setting_name("a@T0").nozzle == 0);
}

TEST_CASE("a plate's problems are listed once, bounded, with the texts as warnings beside them", "[Mcp][PlateProblems]")
{
    const std::vector<ListedProblem> listed{{"check", {true, "Too wide", {{100}, 0, "line_width"}}, {}},
                                            {"slice", warning("Floating", {{100}}), "support_material"},
                                            {"slice", warning("Floating", {{100}}), "support_material"},
                                            {"slice", warning("Floating", {{200}}), "support_material"},
                                            {"gcode", warning(""), {}}};
    const json out = problems_json(listed, lookup);
    REQUIRE(out["problems"].size() == 3);
    CHECK(out["problems"][0] == json::parse(R"({"level": "error", "source": "check", "text": "Too wide", "setting": "line_width",
                                                "objects": [{"index": 0, "name": "Cube"}]})"));
    CHECK(out["problems"][2]["step"] == "support_material");
    CHECK(out["problems"][2]["objects"][0]["index"] == 1);
    CHECK(out["warnings"] == json::parse(R"(["Too wide", "Floating"])"));
    CHECK_FALSE(out.contains("problems_left_out"));

    std::vector<ListedProblem> many;
    for (std::size_t i = 0; i < kMaxProblems + 7; ++i)
        many.push_back({"slice", warning("Warning " + std::to_string(i)), {}});
    const json cut = problems_json(many, lookup);
    CHECK(cut["problems"].size() == kMaxProblems);
    CHECK(cut["problems_left_out"] == 7);
    CHECK(problems_json({}, lookup) == json::parse(R"({"problems": [], "warnings": []})"));
}

TEST_CASE("a skipped plate says why it was skipped", "[Mcp][PlateProblems]")
{
    // Its own check failed: the first error of it, not a warning before it and not what an earlier slice ended with.
    const json failed = skip_reason_json(problems_json({{"slice", {true, "Empty layer", {}}, {}},
                                                        {"check", warning("Too cold"), {}},
                                                        {"check", {true, "Too wide", {{100}, 0, "line_width"}}, {}}},
                                                       lookup));
    CHECK(failed == json::parse(R"({"reason_code": "check_failed", "reason": "Too wide"})"));
    // Slice All stopped at another plate.
    CHECK(skip_reason_json(problems_json({{"check", warning("Too cold"), {}}}, lookup))["reason_code"] == "not_reached");
    CHECK(skip_reason_json(problems_json({{"slice", {true, "Empty layer", {}}, {}}}, lookup))["reason_code"] == "not_reached");
    CHECK(skip_reason_json(json::object())["reason_code"] == "not_reached");
    CHECK(skip_reason_json(json())["reason_code"] == "gone");
    // The reason goes through the same filter as the problems: no login of an address in it.
    const json hidden = skip_reason_json(problems_json({{"check", {true, "No answer from http://user:secret@192.0.2.1/x", {}}, {}}}, lookup));
    CHECK(hidden["reason"].get<std::string>().find("secret") == std::string::npos);
}

TEST_CASE("a text is cut between characters and says so", "[Mcp][PlateProblems]")
{
    bool cut = true;
    CHECK(reply_text("short", 5, &cut) == "short");
    CHECK_FALSE(cut);
    CHECK(reply_text("ab\xC3\xA9", 3, &cut) == "ab"); // the e with an accent does not fit
    CHECK(cut);
    CHECK_NOTHROW(json(reply_text("bad \xFF byte")).dump());
    const json out = problems_json({{"slice", warning(std::string(kMaxProblemText + 1, 'x')), {}}}, lookup);
    CHECK(out["problems"][0]["cut"] == true);
    CHECK(out["problems"][0]["text"].get<std::string>().size() == kMaxProblemText);
}

TEST_CASE("an address in a text loses its login, query and fragment", "[Mcp][PlateProblems]")
{
    CHECK(hide_address_secrets("No address: a@b?c") == "No address: a@b?c");
    CHECK(hide_address_secrets("see https://example.com/a/b now") == "see https://example.com/a/b now");
    CHECK(hide_address_secrets("see https://example.com/a?key=1#x now") == "see https://example.com/a... now");
    CHECK(hide_address_secrets("http://me:pw@192.0.2.1/x") == "http://192.0.2.1/x");
    CHECK(hide_address_secrets("http://192.0.2.1/@x") == "http://192.0.2.1/@x");
    CHECK(hide_address_secrets("a://b?c d://e?f") == "a://b... d://e...");
    CHECK(hide_address_secrets("ends ://") == "ends ://");
}

TEST_CASE("a daily tip is given without its bold marks, and a folded one without its text", "[Mcp][PlateProblems]")
{
    const json tip = tip_json("\x02Head\x03\nUse \x02Lay\x03 on \xC3\xA9", 3, 40, false);
    CHECK(tip == json{{"text", "Head\nUse Lay on \xC3\xA9"}, {"page", 3}, {"pages", 40}});
    CHECK(tip_json(std::string(kMaxProblemText + 1, 'x'), 1, 1, false)["cut"] == true);
    CHECK(tip_json("not shown", 3, 40, true) == json{{"collapsed", true}});
}

TEST_CASE("only a notification button's ref is read as one", "[Mcp][PlateProblems]")
{
    const std::optional<NotificationRef> ref = parse_notification_ref("n12.link");
    REQUIRE(ref);
    CHECK(ref->serial == 12);
    CHECK(ref->button == "link");
    for (const char* other : {"", "n", "n.", "n12", "n12.", "n.link", "w12", "m7", "nx.link", "w12.link", "n99999999999999999999.link"})
        CHECK_FALSE(parse_notification_ref(other));
}
