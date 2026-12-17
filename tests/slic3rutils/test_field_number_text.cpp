// OrcaSlicer #17704: field numbers drop trailing zeros at the separator the UI locale wrote, and
// parse back whichever decimal separator they show.
#include <catch2/catch.hpp>

#include "slic3r/GUI/Field.hpp"
#include "libslic3r/LocalesUtils.hpp"

#include <clocale>
#include <string>
#include <wx/numformatter.h>
#include <wx/string.h>

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

// Switches the process-wide numeric locale (the C locale) to one whose decimal separator is a comma,
// when the system has one installed. Restores it when destroyed.
struct ProcessCommaNumericLocale
{
    std::string previous { std::setlocale(LC_NUMERIC, nullptr) };
    bool apply()
    {
        for (const char* name : { "de_DE.UTF-8", "de_DE.utf8", "de_DE", "de-DE", "German_Germany.1252" })
            if (std::setlocale(LC_NUMERIC, name) != nullptr && !is_decimal_separator_point())
                return true;
        std::setlocale(LC_NUMERIC, previous.c_str());
        return false;
    }
    ~ProcessCommaNumericLocale() { std::setlocale(LC_NUMERIC, previous.c_str()); }
};

} // namespace

TEST_CASE("Numbers drop trailing zeros when the C locale writes a comma and the UI locale a point", "[Field]")
{
    ProcessCommaNumericLocale comma;
    if (!comma.apply()) {
        WARN("no locale with a comma decimal separator is installed");
        return;
    }
    if (wxNumberFormatter::GetDecimalSeparator() != '.') {
        WARN("the UI locale does not write a decimal point");
        return;
    }

    // Edge: wxWidgets 3.1 writes through the C library here, so the separator in the text is the C
    // locale's comma; newer wxWidgets writes the UI locale's point. Either way the zeros must go.
    const wxString fifth = double_to_string(0.2);
    CHECK((fifth == wxString("0.2") || fifth == wxString("0,2")));
    const wxString other = double_to_string(0.42);
    CHECK((other == wxString("0.42") || other == wxString("0,42")));
    CHECK(double_to_string(100.) == wxString("100"));
}

TEST_CASE("Field numbers parse back whichever decimal separator they show", "[Field]")
{
    ProcessCommaNumericLocale comma;
    if (!comma.apply()) {
        WARN("no locale with a comma decimal separator is installed");
        return;
    }

    double value = 0.;
    // As point fields write it, in the UI locale.
    REQUIRE(string_to_double_any_separator(wxNumberFormatter::ToString(0.5, 2, wxNumberFormatter::Style_None), &value));
    CHECK(value == Approx(0.5).margin(1e-12));
    REQUIRE(string_to_double_any_separator("0.25", &value));
    CHECK(value == Approx(0.25).margin(1e-12));
    REQUIRE(string_to_double_any_separator("0,25", &value));
    CHECK(value == Approx(0.25).margin(1e-12));
    REQUIRE(string_to_double_any_separator("-1,5", &value));
    CHECK(value == Approx(-1.5).margin(1e-12));
    // Accepted by ToDouble before, so typing it must keep working.
    REQUIRE(string_to_double_any_separator("0.", &value));
    CHECK(value == Approx(0.).margin(1e-12));
    CHECK_FALSE(string_to_double_any_separator("abc", &value));
}
