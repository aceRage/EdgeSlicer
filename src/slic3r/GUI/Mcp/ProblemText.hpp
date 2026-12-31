#pragma once

// How the MCP commands write a plate's problems and the notifications on screen (Tools/PlateTools.cpp,
// Tools/AppTools.cpp): bounded texts, settings by their key, objects as object_list names them. Free of wx, so it is
// unit-tested.

#include "slic3r/GUI/Operations/PlateProblems.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

constexpr std::size_t kMaxProblems      = 50;   // of one plate
constexpr std::size_t kMaxProblemText   = 1000; // bytes of one text
constexpr std::size_t kMaxProblemTarget = 50;   // objects of one problem

// `text` as a reply gives it: valid UTF-8, without what a web address may carry as a secret (hide_address_secrets),
// at most `limit` bytes and never cut inside a character. `cut`, when given, says whether there was more.
std::string reply_text(const std::string& text, std::size_t limit = kMaxProblemText, bool* cut = nullptr);
// `text` with the user name and password, the query and the fragment of every address in it ("scheme://...") left out.
std::string hide_address_secrets(const std::string& text);

// Edge (mcp gaps 22): the daily tip in the slicing progress card: {"text", "cut"?, "page", "pages"}, the text without the marks that
// make a word bold or draw an icon; {"collapsed": true} for one that is folded away.
nlohmann::json tip_json(const std::string& text, std::size_t page, std::size_t pages, bool collapsed);

// A setting as a notification's link names it: "outer_wall_line_width@T2" is that setting of the second nozzle's own
// process. `nozzle` counts from 1, 0 for none.
struct SettingName
{
    std::string key;
    int         nozzle = 0;
};
SettingName setting_name(const std::string& link_key);

// Where an object of a target is now, as object_list counts it; nothing when it is gone.
struct NamedObject
{
    int         index = -1;
    std::string name;
    int         instance = -1; // of the instance asked for, -1 for none
};
using ObjectLookup = std::function<std::optional<NamedObject>(std::size_t object_id, std::size_t instance_id)>;

// {"objects": [{"index", "name", "instance"?}], "objects_left_out"?, "setting"?, "nozzle"?}: only what the target has.
nlohmann::json target_json(const Ops::ProblemTarget& target, const ObjectLookup& lookup);

// One problem of a plate, with where it was found: "check" (before a slice), "slice" (while slicing) or "gcode".
struct ListedProblem
{
    std::string       source;
    Ops::PlateProblem problem;
    std::string       step; // the slicing step a warning belongs to
};

// The problems with the same text, source and target once, at most kMaxProblems of them: "problems", and "warnings" (each
// text once, as before). "problems_left_out" counts what did not fit.
nlohmann::json problems_json(const std::vector<ListedProblem>& problems, const ObjectLookup& lookup);

// Edge (mcp gaps 21): why plate_slice skipped a plate, from what plate_list says of it now (problems_json with `checked`):
// {"reason_code", "reason"}. "check_failed": the check before a slice found an error, whose text is the reason;
// "not_reached": no such error is noted, so the slice ended before it; "gone": there is no such plate (`plate` is null). An
// error of an earlier slice of the plate is no reason: that slice had passed the check.
nlohmann::json skip_reason_json(const nlohmann::json& plate);

// A button of a notification on screen, as app_state names it: "n12.link".
struct NotificationRef
{
    std::uint64_t serial = 0;
    std::string   button; // "link", "more", "minimize", "close", "cancel", "eject"
};
// Nothing for any other ref (widget_list's w12, m7 ...). The button's name is not checked here.
std::optional<NotificationRef> parse_notification_ref(const std::string& ref);

}}} // namespace Slic3r::GUI::Mcp
