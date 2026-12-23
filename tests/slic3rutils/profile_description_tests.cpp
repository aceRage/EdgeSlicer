#include <catch2/catch.hpp>

#include "slic3r/Utils/ProfileDescription.hpp"

#include <wx/arrstr.h>
#include <wx/buffer.h>
#include <wx/translation.h>

#include <string>

using namespace Slic3r;

namespace {

const std::string STOCK      = ProfileDescription::PROCESS_DESCRIPTIONS[0];
const std::string TRANSLATED = "Kleine Schichth\xC3\xB6he.";

// A compiled gettext catalogue that knows one string.
std::string one_string_catalog(const std::string& id, const std::string& text)
{
    const std::string header = "Content-Type: text/plain; charset=UTF-8\n";
    std::string       out;
    auto              number = [&out](std::size_t n) {
        for (int shift = 0; shift < 32; shift += 8)
            out.push_back(char((n >> shift) & 0xFF));
    };
    const std::size_t ids = 28 + 2 * 16, texts = ids + 1 + id.size() + 1;
    number(0x950412de);
    number(0);  // revision
    number(2);  // strings: the header, whose id is empty, and ours
    number(28); // where the table of the ids starts
    number(28 + 16);
    number(0);  // no hash table
    number(0);
    number(0);
    number(ids);
    number(id.size());
    number(ids + 1);
    number(header.size());
    number(texts);
    number(text.size());
    number(texts + header.size() + 1);
    out.push_back('\0');
    out.append(id).push_back('\0');
    out.append(header).push_back('\0');
    out.append(text).push_back('\0');
    return out;
}

class OneStringLoader : public wxTranslationsLoader
{
public:
    wxMsgCatalog* LoadCatalog(const wxString& domain, const wxString&) override
    {
        const std::string data = one_string_catalog(STOCK, TRANSLATED);
        return wxMsgCatalog::CreateFromData(wxScopedCharBuffer::CreateNonOwned(data.data(), data.size()), domain);
    }
    wxArrayString GetAvailableTranslations(const wxString&) const override
    {
        wxArrayString langs;
        langs.Add("de");
        return langs;
    }
};

} // namespace

TEST_CASE("The description of a stock preset is shown in the user's language", "[ProfileDescription]")
{
    if (wxTranslations::Get() == nullptr)
        wxTranslations::Set(new wxTranslations());
    wxTranslations& translations = *wxTranslations::Get();
    translations.SetLoader(new OneStringLoader());
    translations.SetLanguage("de");
    REQUIRE(translations.AddCatalog("profile_description_test"));

    SECTION("A stock preset's is translated")
    {
        CHECK(ProfileDescription::shown(STOCK, true) == wxString::FromUTF8(TRANSLATED.c_str()));
    }
    SECTION("A preset of the user's own is shown as written, even with the same text")
    {
        CHECK(ProfileDescription::shown(STOCK, false) == wxString::FromUTF8(STOCK.c_str()));
    }
    SECTION("A text without a translation stays as the profile has it")
    {
        const std::string untranslated = ProfileDescription::PROCESS_DESCRIPTIONS[1];
        CHECK(ProfileDescription::shown(untranslated, true) == wxString::FromUTF8(untranslated.c_str()));
        const std::string umlaut = "F\xC3\xBCr 0,4 mm";
        CHECK(ProfileDescription::shown(umlaut, true) == wxString::FromUTF8(umlaut.c_str()));
    }
    SECTION("No description stays none: the empty string is the catalogue's own header")
    {
        CHECK(ProfileDescription::shown("", true).empty());
        CHECK(ProfileDescription::shown("", false).empty());
    }
}
