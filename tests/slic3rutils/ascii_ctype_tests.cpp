#include <catch2/catch.hpp>

#include "libslic3r/AsciiCtype.hpp"
#include "libslic3r/CostOverrides.hpp"
#include "libslic3r/CustomModels.hpp"
#include "libslic3r/FilamentSyncMatch.hpp"
#include "slic3r/GUI/PrinterTimelapse.hpp"
#include "slic3r/Utils/PrinterStorage.hpp"
#include "slic3r/Utils/VendorConnector.hpp"

#include <cctype>
#include <clocale>
#include <string>

namespace {

// Switches LC_CTYPE to a UTF-8 locale for one test, as wxWidgets' start-up does on macOS, and puts the old one back.
struct Utf8Ctype
{
    std::string saved;
    bool        active = false;
    Utf8Ctype()
    {
        if (const char* now = std::setlocale(LC_CTYPE, nullptr))
            saved = now;
        for (const char* name : {"en_US.UTF-8", "C.UTF-8", "UTF-8", ".UTF-8", "en_US.utf8"})
            if (std::setlocale(LC_CTYPE, name) != nullptr) {
                active = true;
                break;
            }
    }
    ~Utf8Ctype()
    {
        if (!saved.empty())
            std::setlocale(LC_CTYPE, saved.c_str());
    }
};

} // namespace

TEST_CASE("Ascii ctype: only ASCII letters and digits count, whatever the locale", "[AsciiCtype]")
{
    Utf8Ctype utf8;
    for (int c = 0; c < 256; ++c) {
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        CHECK(Slic3r::is_ascii_alpha((unsigned char) c) == alpha);
        CHECK(Slic3r::is_ascii_digit((unsigned char) c) == digit);
        CHECK(Slic3r::is_ascii_alnum((unsigned char) c) == (alpha || digit));
    }
}

TEST_CASE("Ascii ctype: URL encoders escape UTF-8 bytes under a UTF-8 locale", "[AsciiCtype]")
{
    Utf8Ctype utf8;
    if (!utf8.active)
        WARN("no UTF-8 locale on this machine: the encoders run under the current one");
    else
        INFO("LC_CTYPE " << std::setlocale(LC_CTYPE, nullptr) << ", isalnum(0xC3) " << (std::isalnum(0xC3) != 0));

    CHECK(Slic3r::Vendors::url_encode("é") == "%C3%A9");
    CHECK(Slic3r::GUI::Timelapse::url_encode("ä à.mp4") == "%C3%A4%20%C3%A0.mp4");
    CHECK(Slic3r::GUI::Timelapse::content_disposition("ä.mp4").find("filename*=UTF-8''%C3%A4.mp4") != std::string::npos);
    CHECK(Slic3r::PrinterStorage::encode_path("Zeitraffer \xC3\xA4.gcode") == "Zeitraffer%20%C3%A4.gcode");
}

TEST_CASE("Ascii ctype: space and case act on ASCII only, whatever the locale", "[AsciiCtype]")
{
    Utf8Ctype utf8;
    for (int c = 0; c < 256; ++c) {
        const unsigned char b     = (unsigned char) c;
        const bool          upper = c >= 'A' && c <= 'Z';
        const bool          lower = c >= 'a' && c <= 'z';
        CHECK(Slic3r::is_ascii_space(b) == (c == ' ' || (c >= '\t' && c <= '\r')));
        CHECK(Slic3r::is_ascii_upper(b) == upper);
        CHECK(Slic3r::is_ascii_lower(b) == lower);
        CHECK(Slic3r::is_ascii_punct(b) == (c > ' ' && c < 0x7F && !Slic3r::is_ascii_alnum(b)));
        CHECK(Slic3r::ascii_tolower(b) == (upper ? b + 32 : b));
        CHECK(Slic3r::ascii_toupper(b) == (lower ? b - 32 : b));
        CHECK(Slic3r::ascii_tolower(char(b)) == char(upper ? b + 32 : b));
    }
}

TEST_CASE("Ascii ctype: trims and lowercasing keep UTF-8 whole under a UTF-8 locale", "[AsciiCtype]")
{
    Utf8Ctype utf8;
    if (!utf8.active)
        WARN("no UTF-8 locale on this machine: the helpers run under the current one");
    // "à" is C3 A0, and A0 is a space in a UTF-8 C locale; "Ä" is C3 84, and tolower(0xC3) is 0xE3 there.
    CHECK(Slic3r::FilamentSyncMatch::base_name("Filament \xC3\xA0 @U1 0.4 nozzle") == "Filament \xC3\xA0");
    CHECK(Slic3r::CostOverrides::family_key("Fabbrix", "pla", "Gr\xC3\xBCn  \xC3\x84ra \xC3\xA0") == "fabbrix|PLA|gr\xC3\xBCn \xC3\x84ra \xC3\xA0");
    CHECK(Slic3r::custom_models::library_file_name("W\xC3\xBCrfel \xC3\xA0").find("W\xC3\xBCrfel \xC3\xA0") == 0);
}
