#include <catch2/catch.hpp>

#include "libslic3r/WarningText.hpp"

#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

struct RaisedWarning
{
    int         id;
    std::string text;
};

size_t count_occurrences(const std::string &text, const std::string &what)
{
    size_t n = 0;
    for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + 1))
        ++n;
    return n;
}

// Replays what the GUI does while one object's posSupportMaterial raises its warnings one after another: on every
// warning event Plater::priv::on_slicing_update pushes all current warnings of the step, and NotificationManager keeps
// one notification per warning id, appending each pushed text to it. `append` is the notification's append step.
std::map<int, std::string> replay(const std::vector<RaisedWarning>                         &raised,
                                  const std::function<void(std::string &, const std::string &)> &append)
{
    std::map<int, std::string> notifications;
    std::vector<RaisedWarning> current;
    for (const RaisedWarning &w : raised) {
        current.push_back(w);
        for (const RaisedWarning &c : current) {
            auto it = notifications.find(c.id);
            if (it == notifications.end())
                notifications.emplace(c.id, "Warning:\n" + c.text);
            else
                append(it->second, c.text);
        }
    }
    return notifications;
}

const std::string stab_text = "Object METALGREYMON_LOW_LEFT_WING.stl: 2 painted stabilizer point(s) cannot be reached by a "
                              "printable strut (the first at a height of 65.3 mm). Move the paint higher, away from the bed "
                              "or out of recesses, or give the struts more room.";
const std::string fin_text  = "Object METALGREYMON_LOW_LEFT_WING.stl: 5 painted fin spot(s) cannot get a fin standing on the "
                              "build plate beside them (the first at a height of 2.2 mm). Paint them on a side of the part, "
                              "lower down, or with more room around them.";
const std::string tail_text = "Object METALGREYMON_LOW_LEFT_WING.stl: its support fins reach up to 3.1 mm beyond the object.";

const std::vector<RaisedWarning> owner_sequence{ { 1, stab_text }, { 2, fin_text }, { 3, tail_text } };

} // namespace

TEST_CASE("Warning replay: the old append repeats a warning once per later warning of the step", "[WarningDedup]")
{
    // The behaviour before the fix, kept to show the replay reproduces the owner's report (3x, 2x, 1x).
    const auto naive = replay(owner_sequence, [](std::string &text, const std::string &s) { text += "\n" + s; });
    CHECK(count_occurrences(naive.at(1), stab_text) == 3);
    CHECK(count_occurrences(naive.at(2), fin_text) == 2);
    CHECK(count_occurrences(naive.at(3), tail_text) == 1);
}

TEST_CASE("Warning replay: each warning shows once with append_unique_block", "[WarningDedup]")
{
    const auto fixed = replay(owner_sequence, [](std::string &text, const std::string &s) { append_unique_block(text, s); });
    CHECK(fixed.at(1) == "Warning:\n" + stab_text);
    CHECK(fixed.at(2) == "Warning:\n" + fin_text);
    CHECK(fixed.at(3) == "Warning:\n" + tail_text);
}

TEST_CASE("Warning replay: distinct texts under one id are all kept", "[WarningDedup]")
{
    // Same warning id, another object, then the same object with another count: three distinct lines.
    const std::string other_object = "Object Other.stl: 2 painted stabilizer point(s) cannot be reached by a printable strut "
                                     "(the first at a height of 65.3 mm).";
    const std::string other_count  = "Object METALGREYMON_LOW_LEFT_WING.stl: 3 painted stabilizer point(s) cannot be reached.";
    const auto        fixed        = replay({ { 1, stab_text }, { 1, other_object }, { 2, fin_text }, { 1, other_count } },
                                            [](std::string &text, const std::string &s) { append_unique_block(text, s); });
    CHECK(count_occurrences(fixed.at(1), stab_text) == 1);
    CHECK(count_occurrences(fixed.at(1), other_object) == 1);
    CHECK(count_occurrences(fixed.at(1), other_count) == 1);
    CHECK(count_occurrences(fixed.at(2), fin_text) == 1);
}

TEST_CASE("append_unique_block matches whole lines only", "[WarningDedup]")
{
    std::string text = "Warning:\nObject A: 12 painted fin spot(s)";
    // "2 painted ..." is inside "12 painted ..." but is not the same line.
    CHECK(append_unique_block(text, "2 painted fin spot(s)"));
    CHECK(text == "Warning:\nObject A: 12 painted fin spot(s)\n2 painted fin spot(s)");
    // Now it is there as a whole line, and so is the first one.
    CHECK_FALSE(append_unique_block(text, "2 painted fin spot(s)"));
    CHECK_FALSE(append_unique_block(text, "Object A: 12 painted fin spot(s)"));
    // A prefix of an existing line is a different warning.
    CHECK(append_unique_block(text, "Object A: 12 painted"));

    // A multi-line warning is matched as a block.
    std::string multi = "Warning:\nline one\nline two";
    CHECK_FALSE(append_unique_block(multi, "line one\nline two"));
    CHECK(append_unique_block(multi, "line one\nline three"));

    CHECK(text_has_block("abc", "abc"));
    CHECK_FALSE(text_has_block("xabc", "abc"));
    CHECK_FALSE(text_has_block("abcx", "abc"));
}
