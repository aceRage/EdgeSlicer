// OrcaSlicer #17851: the OBJ parser reads numbers with a decimal point even when the process locale
// (which the GUI sets from its language) uses a decimal comma.
#include <catch2/catch.hpp>

#include <clocale>
#include <cstddef>
#include <sstream>
#include <string>

#include "libslic3r/Format/objparser.hpp"
#include "libslic3r/LocalesUtils.hpp"

using namespace Slic3r;

namespace {

// Switches the process-wide numeric locale to one whose decimal separator is a comma, when the system
// has one installed. Restores it when destroyed.
struct ProcessCommaNumericLocale
{
    std::string previous { std::setlocale(LC_NUMERIC, nullptr) };
    bool apply()
    {
        for (const char* name : { "de_DE.UTF-8", "de_DE.utf8", "de_DE", "de-DE", "German_Germany.1252" })
            if (std::setlocale(LC_NUMERIC, name) != nullptr)
                return true;
        return false;
    }
    ~ProcessCommaNumericLocale() { std::setlocale(LC_NUMERIC, previous.c_str()); }
};

} // namespace

TEST_CASE("strtod_decimal_point parses what strtod parses in the C locale", "[LocalesUtils]")
{
    struct Case { const char *text; double value; size_t length; };
    const Case cases[] = {
        { "5", 5., 1 },
        { "  12.5 7", 12.5, 6 },
        { "\t+3", 3., 3 },
        { "-1.25", -1.25, 5 },
        { "1e2", 100., 3 },
        { ".5", 0.5, 2 },
        { "0,5", 0., 1 },
        { "+-5", 0., 0 },
        { "", 0., 0 },
        { "abc", 0., 0 },
    };
    for (const Case &c : cases) {
        DYNAMIC_SECTION("parse [" << c.text << "]") {
            char *end = nullptr;
            CHECK(strtod_decimal_point(c.text, &end) == Approx(c.value).margin(1e-12));
            CHECK(size_t(end - c.text) == c.length);
        }
    }
}

TEST_CASE("strtod_decimal_point reads a decimal point when the process locale uses a comma", "[LocalesUtils]")
{
    ProcessCommaNumericLocale comma;
    if (! comma.apply()) {
        WARN("no locale with a comma decimal separator is installed");
        return;
    }
    const char *text = "0.5 1";
    char *end = nullptr;
    CHECK(strtod_decimal_point(text, &end) == Approx(0.5).margin(1e-12));
    CHECK(end == text + 3);
}

TEST_CASE("OBJ numbers with a decimal point load when the process locale uses a decimal comma", "[OBJ][LocalesUtils]")
{
    ProcessCommaNumericLocale comma;
    if (! comma.apply()) {
        WARN("no locale with a comma decimal separator is installed");
        return;
    }
    std::istringstream stream("v 0.5 0.25 10.5\nv 10.5 0.5 0.5\nv 0.5 10.5 0.5\n"
                              "vt 0.25 0.5\n"
                              "vn 0.5 0.5 0.5\n"
                              "f 1/1 2/1 3/1\n");
    ObjParser::ObjData data;
    REQUIRE(ObjParser::objparse(stream, data));
    // Each vertex is stored as x y z plus four colour values.
    REQUIRE(data.coordinates.size() == 3 * 7);
    CHECK(data.coordinates[0] == Approx(0.5f));
    CHECK(data.coordinates[1] == Approx(0.25f));
    CHECK(data.coordinates[2] == Approx(10.5f));
    CHECK(data.coordinates[7] == Approx(10.5f));
    REQUIRE(data.textureCoordinates.size() >= 2);
    CHECK(data.textureCoordinates[0] == Approx(0.25f));
    CHECK(data.textureCoordinates[1] == Approx(0.5f));
    REQUIRE(data.normals.size() >= 3);
    CHECK(data.normals[0] == Approx(0.5f));
}
