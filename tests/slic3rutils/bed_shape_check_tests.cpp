// The check on the numbers typed into the Bed Shape dialog: a size or diameter that is no number, 0, negative or too
// large is refused, and so is an origin too far away. An empty field, 0 and a negative diameter passed unnoticed before.
//
// GUI_App.hpp first: Windows headers that the GUI headers' boost::asio path needs.
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/BedShapeDialog.hpp"

#include <catch2/catch.hpp>

#include <cmath>
#include <limits>

#include <wx/string.h>

using Slic3r::GUI::BedNumberCheck;
using Slic3r::GUI::check_bed_origin;
using Slic3r::GUI::check_bed_size;

TEST_CASE("Bed Shape: a size or diameter is a number above 0", "[BedShape]")
{
    SECTION("a normal bed") {
        for (const char* text : { "256", "220.5", "0.5", "214700" }) {
            CAPTURE(text);
            CHECK(check_bed_size(wxString(text)) == BedNumberCheck::Ok);
        }
    }
    SECTION("0, a negative number and one beyond the limit are out of range") {
        for (const char* text : { "0", "0.0", "-0", "-4", "-0.5", "214701", "9999999" }) {
            CAPTURE(text);
            CHECK(check_bed_size(wxString(text)) == BedNumberCheck::OutOfRange);
        }
    }
    SECTION("an empty field and text are no number") {
        for (const char* text : { "", " ", "-", ".", "abc", "1e3x", "12 mm" }) {
            CAPTURE(text);
            CHECK(check_bed_size(wxString(text)) == BedNumberCheck::Invalid);
        }
    }
    SECTION("nor are the special values") {
        CHECK(check_bed_size(std::nan("")) == BedNumberCheck::Invalid);
        CHECK(check_bed_size(std::numeric_limits<double>::infinity()) == BedNumberCheck::Invalid);
    }
}

TEST_CASE("Bed Shape: an origin may be 0 or negative", "[BedShape]")
{
    for (const char* text : { "0", "-110", "110", "107350", "-107350" }) {
        CAPTURE(text);
        CHECK(check_bed_origin(wxString(text)) == BedNumberCheck::Ok);
    }
    for (const char* text : { "107351", "-107351" }) {
        CAPTURE(text);
        CHECK(check_bed_origin(wxString(text)) == BedNumberCheck::OutOfRange);
    }
    for (const char* text : { "", "abc" }) {
        CAPTURE(text);
        CHECK(check_bed_origin(wxString(text)) == BedNumberCheck::Invalid);
    }
}
