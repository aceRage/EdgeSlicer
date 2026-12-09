#include <catch2/catch.hpp>

#include "libslic3r/AsciiCtype.hpp"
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
