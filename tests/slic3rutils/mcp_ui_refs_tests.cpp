// MCP port phase 3, first slice (OrcaSlicer #17819): the snapshot text widget_list returns and the table of refs
// behind it. The cases are upstream's (tests/automation/test_mcp_ui.cpp) for the parts of UiRefs this slice uses;
// its cases for ImGui items, locators that act and web pages come with the slices that port those.

#include <catch2/catch.hpp>

#include "plain_wx_app.hpp"

#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/UiRefs.hpp"
#include "slic3r/GUI/Mcp/WindowNames.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"

#include <wx/app.h>
#include <wx/aui/auibar.h>
#include <wx/bitmap.h>
#include <wx/button.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/filedlg.h>
#include <wx/frame.h>
#include <wx/init.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>

#include <nlohmann/json.hpp>

#include <clocale>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r::GUI::Mcp;
using nlohmann::json;

namespace {

struct FakeTarget
{
    std::string name;
    json        locator;
};

UiNode node(const std::string& ref, const std::string& kind, const std::string& label, int depth)
{
    UiNode n;
    n.ref   = ref;
    n.kind  = kind;
    n.label = label;
    n.depth = depth;
    return n;
}

} // namespace

TEST_CASE("Mcp: snapshot text shows depth, ref, kind, label, class and state", "[Mcp]")
{
    UiNode button = node("w2", "button", "Slice plate", 1);
    button.cls    = "Button";
    UiNode check  = node("w3", "checkbox", "Auto arrange", 1);
    check.cls     = "wxCheckBox";
    check.checked = 1;
    check.enabled = false;
    UiNode text   = node("w4", "text", "", 2);
    text.cls      = "TextInput";
    text.value    = "0.2";
    text.focused  = true;
    text.x = 10, text.y = 20, text.w = 80, text.h = 24;
    const std::string out = format_snapshot({node("w1", "window", "EdgeSlicer", 0), button, check, text}, 0);
    CHECK(out ==
          "[w1] window \"EdgeSlicer\"\n"
          "  [w2] button \"Slice plate\" (Button)\n"
          "  [w3] checkbox \"Auto arrange\" (wxCheckBox) [checked] [disabled]\n"
          "    [w4] text = \"0.2\" (TextInput) [focused] @10,20 80x24\n");
}

TEST_CASE("Mcp: a node's note is shown, so a withheld value says so", "[Mcp][Edge]")
{
    UiNode secret = node("w5", "text", "Access code", 0);
    secret.cls    = "TextInput";
    secret.note   = "value withheld";
    const std::string out = format_snapshot({secret}, 0);
    CHECK(out.find("[value withheld]") != std::string::npos);
    CHECK(out.find(" = ") == std::string::npos);
}

TEST_CASE("Mcp: a truncated snapshot ends with a marker naming how much was left out", "[Mcp]")
{
    const std::string out = format_snapshot({node("w1", "window", "Main", 0)}, 37);
    CHECK(out.find("... 37 more nodes") != std::string::npos);
}

// ---- Edge: a value for a control (widget_set) ---------------------------------------------------

TEST_CASE("Mcp: a checkbox takes true or false in the forms people write them", "[Mcp][Edge]")
{
    using nlohmann::json;
    for (const json& yes : {json(true), json(1), json("true"), json("TRUE"), json(" on "), json("yes"), json("1"), json("checked")})
        CHECK(wanted_checked(yes) == std::optional<bool>(true));
    for (const json& no : {json(false), json(0), json("false"), json("Off"), json("no"), json("0"), json("unchecked")})
        CHECK(wanted_checked(no) == std::optional<bool>(false));
    for (const json& neither : {json("maybe"), json(""), json(2), json(-1), json(0.5), json(nullptr), json::array({true}), json::object()})
        CHECK_FALSE(wanted_checked(neither).has_value());
}

TEST_CASE("Mcp: a text field takes a string as it is and a number as JSON writes it", "[Mcp][Edge]")
{
    using nlohmann::json;
    CHECK(wanted_text(json("0.20")) == std::optional<std::string>("0.20"));
    CHECK(wanted_text(json("")) == std::optional<std::string>(""));
    CHECK(wanted_text(json(" 15% ")) == std::optional<std::string>(" 15% "));
    CHECK(wanted_text(json(3)) == std::optional<std::string>("3"));
    CHECK(wanted_text(json(-2)) == std::optional<std::string>("-2"));
    CHECK(wanted_text(json(0.25)) == std::optional<std::string>("0.25"));
    CHECK(wanted_text(json(true)) == std::optional<std::string>("1"));
    CHECK(wanted_text(json(false)) == std::optional<std::string>("0"));
    CHECK_FALSE(wanted_text(json(nullptr)).has_value());
    CHECK_FALSE(wanted_text(json::array({"a"})).has_value());
    CHECK_FALSE(wanted_text(json::object()).has_value());
}

TEST_CASE("Mcp: a row of a list is picked by its label or by its index", "[Mcp][Edge]")
{
    using nlohmann::json;
    const std::vector<std::string> rows{"0.20mm Standard", "0.16mm Optimal", "0.12mm Fine", "Generic PLA"};
    CHECK(pick_option(rows, json("0.16mm Optimal")).index == 1);
    CHECK(pick_option(rows, json(0)).index == 0);
    CHECK(pick_option(rows, json(3)).index == 3);
    // Without regard to case and outer spaces, when no row is written exactly so.
    CHECK(pick_option(rows, json(" generic pla ")).index == 3);
    CHECK(pick_option(rows, json("0.12MM FINE")).index == 2);
    CHECK(pick_option(rows, json("0.16mm Optimal")).error.empty());

    // A string stays a label: "1" is no index.
    const OptionPick digit = pick_option(rows, json("1"));
    CHECK(digit.index == -1);
    CHECK(digit.error.find("not one of the choices") != std::string::npos);
    CHECK(pick_option({"2", "1", "0"}, json("1")).index == 1);
    CHECK(pick_option({"2", "1", "0"}, json(1)).index == 1);
    CHECK(pick_option({"2", "1", "0"}, json("0")).index == 2);
}

TEST_CASE("Mcp: a value that names no row, or more than one, is no pick and lists the rows", "[Mcp][Edge]")
{
    using nlohmann::json;
    const std::vector<std::string> rows{"Bambu PLA Basic", "Generic PLA", "Bambu PLA Basic", "generic pla"};
    const OptionPick none = pick_option(rows, json("Generic PETG"));
    CHECK(none.index == -1);
    CHECK(none.error == "\"Generic PETG\" is not one of the choices");
    REQUIRE(none.details["options"].size() == 4);
    CHECK(none.details["options"][1] == json{{"index", 1}, {"label", "Generic PLA"}});
    CHECK_FALSE(none.details.contains("omitted"));

    // The favourites of a preset list repeat a row: the label alone does not say which.
    const OptionPick twice = pick_option(rows, json("Bambu PLA Basic"));
    CHECK(twice.index == -1);
    CHECK(twice.error.find("2 rows are called \"Bambu PLA Basic\"") != std::string::npos);
    CHECK(twice.error.find("(0, 2)") != std::string::npos);
    CHECK(pick_option(rows, json(2)).index == 2);
    // A row written exactly so wins over one that differs by case.
    CHECK(pick_option(rows, json("Generic PLA")).index == 1);
    CHECK(pick_option(rows, json("generic pla")).index == 3);
    CHECK(pick_option(rows, json("GENERIC PLA")).index == -1);

    for (const json& out_of_range : {json(-1), json(4), json(99)})
        CHECK(pick_option(rows, out_of_range).index == -1);
    CHECK(pick_option(rows, json(4)).error.find("4 rows, counted from 0") != std::string::npos);
    for (const json& wrong : {json(1.5), json(true), json(nullptr), json::array({1})})
        CHECK(pick_option(rows, wrong).index == -1);
    CHECK(pick_option({}, json(0)).index == -1);
    CHECK(pick_option({}, json("x")).index == -1);
}

TEST_CASE("Mcp: a heading or a row that opens something else cannot be picked", "[Mcp][Edge]")
{
    using nlohmann::json;
    const std::vector<std::string> rows{"System presets", "Generic PLA", "Add/Remove filaments", "Generic PLA"};
    const std::vector<bool>        blocked{true, false, true, true};
    CHECK(pick_option(rows, json("Generic PLA"), blocked).index == 1); // the blocked twin does not make it two
    const OptionPick heading = pick_option(rows, json(0), blocked);
    CHECK(heading.index == -1);
    CHECK(heading.error.find("\"System presets\"") != std::string::npos);
    CHECK(pick_option(rows, json("Add/Remove filaments"), blocked).index == -1);
    CHECK(pick_option(rows, json(2), blocked).index == -1);
    // A shorter mask leaves the rows past it free.
    CHECK(pick_option(rows, json(3), {true}).index == 3);
}

TEST_CASE("Mcp: a combo box names its rows on its line, a long list cut short and counted", "[Mcp][Edge]")
{
    CHECK(options_note({"Grid", "Gyroid", "Honeycomb"}, 12) == "options: Grid | Gyroid | Honeycomb");
    CHECK(options_note({"Grid", "Gyroid", "Honeycomb"}, 3) == "options: Grid | Gyroid | Honeycomb");
    CHECK(options_note({"Grid", "Gyroid", "Honeycomb", "Cubic", "Line"}, 2) == "options: Grid | Gyroid (+3 more)");
    CHECK(options_note({"A", "", "B"}, 12) == "options: A | - | B"); // a row without a label keeps its place
    CHECK(options_note({}, 12) == "options: none");

    std::vector<std::string> many;
    for (int i = 0; i < 250; ++i)
        many.push_back("Row " + std::to_string(i));
    const nlohmann::json listing = options_listing(many, 200);
    CHECK(listing["options"].size() == 200);
    CHECK(listing["options"][199] == nlohmann::json{{"index", 199}, {"label", "Row 199"}});
    CHECK(listing["omitted"] == 50);
    CHECK(pick_option(many, nlohmann::json("Row 249")).index == 249);
    CHECK(pick_option(many, nlohmann::json("Row 250")).details["omitted"] == 50);

    UiNode combo = node("w9", "combo", "Sparse infill pattern", 1);
    combo.value  = "Grid";
    combo.note   = options_note({"Grid", "Gyroid", "Honeycomb"}, 2);
    combo.selection = 0;
    const std::string line = format_snapshot({combo}, 0);
    CHECK(line.find("options: Grid | Gyroid (+1 more)") != std::string::npos);
    CHECK(line.find("selected=0") != std::string::npos);

    // Duplicate labels: agents need the index, not only the value string.
    UiNode filament = node("w20", "combo", "Feature filament", 1);
    filament.value  = "PLA";
    filament.selection = 2;
    filament.note   = options_note({"PLA", "PLA", "PLA"}, 12);
    const std::string fil = format_snapshot({filament}, 0);
    CHECK(fil.find("= \"PLA\"") != std::string::npos);
    CHECK(fil.find("selected=2") != std::string::npos);
}

// ---- Edge: what a person can see (off-screen controls) ------------------------------------------

TEST_CASE("Mcp: a control marked scrolled out or off-screen says so on its line", "[Mcp][Edge]")
{
    UiNode gear = node("w16", "button", "Show or hide tabs", 1);
    gear.cls    = "Button";
    gear.shown  = shown_mark(Shown::OffScreen);
    UiNode below  = node("w40", "checkbox", "Spiral vase", 1);
    below.shown   = shown_mark(Shown::ScrolledOut);
    below.checked = 0;
    below.x = 10, below.y = 900, below.w = 80, below.h = 20;
    CHECK(format_snapshot({gear, below, node("w2", "button", "OK", 1)}, 0) ==
          "  [w16] button \"Show or hide tabs\" (Button) [off-screen]\n"
          "  [w40] checkbox \"Spiral vase\" [unchecked] [scrolled out] @10,900 80x20\n"
          "  [w2] button \"OK\"\n");
    CHECK(shown_mark(Shown::Visible).empty());
}

TEST_CASE("Mcp: a control is visible when some of it lies inside every window above it", "[Mcp][Edge]")
{
    const ClipStep panel{{100, 100, 300, 200}, false, false};
    const ClipStep window{{0, 0, 1200, 800}, false, false};
    CHECK(shown_within({120, 120, 80, 24}, {panel, window}) == Shown::Visible);
    // Half out of its panel: a person still sees and can click the half.
    CHECK(shown_within({360, 120, 80, 24}, {panel, window}) == Shown::Visible);
    CHECK(shown_within({120, 290, 80, 24}, {panel, window}) == Shown::Visible);
    // Nothing above it at all (a window's own content).
    CHECK(shown_within({5, 5, 10, 10}, {}) == Shown::Visible);
}

TEST_CASE("Mcp: a control with no size, or outside a window that does not scroll, is off-screen", "[Mcp][Edge]")
{
    const ClipStep panel{{100, 100, 300, 200}, false, false};
    const ClipStep window{{0, 0, 1200, 800}, false, false};
    // No room in its row: laid out with no size.
    CHECK(shown_within({120, 120, 0, 0}, {panel, window}) == Shown::OffScreen);
    CHECK(shown_within({120, 120, 80, 0}, {panel, window}) == Shown::OffScreen);
    // Past the right edge of the window, inside a row wider than the window.
    const ClipStep row{{0, 30, 1600, 36}, false, false};
    CHECK(shown_within({1216, 31, 40, 36}, {row, window}) == Shown::OffScreen);
    // Just touching the edge shares no pixel with the window.
    CHECK(shown_within({1200, 31, 40, 36}, {row, window}) == Shown::OffScreen);
    CHECK(shown_within({1199, 31, 40, 36}, {row, window}) == Shown::Visible);
    // Left of and above its panel.
    CHECK(shown_within({10, 120, 80, 24}, {panel, window}) == Shown::OffScreen);
    CHECK(shown_within({120, 10, 80, 24}, {panel, window}) == Shown::OffScreen);
    // Inside its panel, but in the part of the panel the window cuts off.
    const ClipStep wide_panel{{1100, 100, 400, 200}, false, false};
    CHECK(shown_within({1300, 120, 80, 24}, {wide_panel, window}) == Shown::OffScreen);
    CHECK(shown_within({1150, 120, 80, 24}, {wide_panel, window}) == Shown::Visible);
}

TEST_CASE("Mcp: a control outside a panel that scrolls that way is scrolled out", "[Mcp][Edge]")
{
    const ClipStep scrolled{{100, 100, 300, 200}, false, true}; // scrolls up and down only
    const ClipStep window{{0, 0, 1200, 800}, false, false};
    CHECK(shown_within({120, 900, 80, 24}, {scrolled, window}) == Shown::ScrolledOut);
    CHECK(shown_within({120, -50, 80, 24}, {scrolled, window}) == Shown::ScrolledOut);
    // Out sideways, where the panel does not scroll: scrolling cannot bring it back.
    CHECK(shown_within({500, 120, 80, 24}, {scrolled, window}) == Shown::OffScreen);
    CHECK(shown_within({500, 900, 80, 24}, {scrolled, window}) == Shown::OffScreen);
    const ClipStep both{{100, 100, 300, 200}, true, true};
    CHECK(shown_within({500, 900, 80, 24}, {both, window}) == Shown::ScrolledOut);
    // A plain panel between the control and the scrolling one does not hide the answer: the control is out of the
    // plain panel's part that shows, which is the nearest refusal.
    const ClipStep group{{100, 100, 300, 2000}, false, false};
    CHECK(shown_within({120, 900, 80, 24}, {group, scrolled, window}) == Shown::ScrolledOut);
    // A collapsed scrolling panel shows nothing, however it scrolls.
    const ClipStep collapsed{{100, 100, 300, 0}, false, true};
    CHECK(shown_within({120, 900, 80, 24}, {collapsed, window}) == Shown::OffScreen);
    // The nearest window that hides it decides: scrolled out of the inner panel, whatever the outer one does.
    const ClipStep outer{{0, 0, 600, 400}, false, true};
    CHECK(shown_within({120, 900, 80, 24}, {scrolled, outer, window}) == Shown::ScrolledOut);
    // Inside the inner panel, in the part of it the outer scrolling panel has scrolled away.
    const ClipStep inner_low{{100, 500, 300, 200}, false, true};
    CHECK(shown_within({120, 520, 80, 24}, {inner_low, outer, window}) == Shown::ScrolledOut);
}

TEST_CASE("Mcp: the parts two rectangles share", "[Mcp][Edge]")
{
    const UiRect both = intersection({0, 0, 100, 50}, {60, 20, 100, 100});
    CHECK((both.x == 60 && both.y == 20 && both.w == 40 && both.h == 30));
    const UiRect none = intersection({0, 0, 10, 10}, {50, 50, 10, 10});
    CHECK((none.w == 0 && none.h == 0));
}

TEST_CASE("Mcp: how far a panel scrolls to bring a control inside it", "[Mcp][Edge]")
{
    // Inside already.
    CHECK(scroll_delta(10, 20, 200) == 0);
    CHECK(scroll_delta(0, 200, 200) == 0);
    // Below: just far enough for its end to be inside.
    CHECK(scroll_delta(500, 20, 200) == 320);
    CHECK(scroll_delta(190, 20, 200) == 10);
    // Above: back to its start.
    CHECK(scroll_delta(-40, 20, 200) == -40);
    // Longer than the panel: to its start, not past it.
    CHECK(scroll_delta(500, 300, 200) == 500);
    CHECK(scroll_delta(50, 300, 200) == 50);

    // Whole scroll units, rounded away from 0 so the control is wholly inside.
    CHECK(scroll_units(320, 10) == 32);
    CHECK(scroll_units(321, 10) == 33);
    CHECK(scroll_units(1, 10) == 1);
    CHECK(scroll_units(-40, 10) == -4);
    CHECK(scroll_units(-41, 10) == -5);
    CHECK(scroll_units(0, 10) == 0);
    // An axis that does not scroll.
    CHECK(scroll_units(320, 0) == 0);
    CHECK(scroll_units(320, -1) == 0);
}

TEST_CASE("Mcp: refs are never reused and resolve to their payload while alive", "[Mcp]")
{
    RefTable<FakeTarget>  refs;
    std::set<std::string> seen;
    for (int i = 0; i < 100; ++i)
        CHECK(seen.insert(refs.add('w', 1, FakeTarget{"t" + std::to_string(i), {}}, [] { return true; })).second);
    std::string       err;
    const std::string ref = refs.add('m', 1, FakeTarget{"menu", {{"menu", "File>Open"}}}, [] { return true; });
    CHECK(ref.front() == 'm');
    const FakeTarget* t = refs.resolve(ref, 1, err);
    REQUIRE(t != nullptr);
    CHECK(t->name == "menu");
    CHECK(t->locator == json{{"menu", "File>Open"}});
    CHECK(refs.resolve("w999999", 1, err) == nullptr);
    CHECK(err.find("Unknown ref") != std::string::npos);
}

TEST_CASE("Mcp: a ref whose element is gone is stale", "[Mcp]")
{
    RefTable<FakeTarget> refs;
    bool                 alive = true;
    const std::string    ref   = refs.add('w', 1, FakeTarget{"button", {}}, [&] { return alive; });
    std::string          err;
    CHECK(refs.resolve(ref, 1, err) != nullptr);
    alive = false;
    CHECK(refs.resolve(ref, 1, err) == nullptr);
    CHECK(err.find("Stale ref") != std::string::npos);
}

TEST_CASE("Mcp: a ref from before a UI rebuild is stale", "[Mcp]")
{
    RefTable<FakeTarget> refs;
    const std::string    ref = refs.add('w', 3, FakeTarget{"button", {}}, [] { return true; });
    std::string          err;
    CHECK(refs.resolve(ref, 3, err) != nullptr);
    CHECK(refs.resolve(ref, 4, err) == nullptr);
    CHECK(err.find("Stale ref") != std::string::npos);
}

TEST_CASE("Mcp: a menu ref is stale when its label path changed", "[Mcp]")
{
    RefTable<FakeTarget> refs;
    std::string          current_path = "File>Export>Export G-code";
    const std::string    taken        = current_path;
    const std::string    ref = refs.add('m', 1, FakeTarget{"export", {{"menu", taken}}}, [&] { return current_path == taken; });
    std::string          err;
    CHECK(refs.resolve(ref, 1, err) != nullptr);
    current_path = "Datei>Exportieren>G-Code exportieren";
    CHECK(refs.resolve(ref, 1, err) == nullptr);
}

TEST_CASE("Mcp: the ref table forgets the oldest refs beyond its cap", "[Mcp]")
{
    RefTable<FakeTarget> refs;
    const std::string    first = refs.add('w', 1, FakeTarget{}, [] { return true; });
    for (std::size_t i = 0; i < RefTable<FakeTarget>::kMaxRefs; ++i)
        refs.add('w', 1, FakeTarget{}, [] { return true; });
    std::string err;
    CHECK(refs.resolve(first, 1, err) == nullptr);
    CHECK(err.find("Unknown ref") != std::string::npos);
}

TEST_CASE("Mcp: a field is a secret by what it is called", "[Mcp][Edge]")
{
    CHECK(secret_by_name("Access code", ""));
    CHECK(secret_by_name("API Key / Password", ""));
    CHECK(secret_by_name("", "printhost_apikey"));
    CHECK(secret_by_name("", "printhost_password"));
    CHECK(secret_by_name("Bearer token", ""));
    CHECK(secret_by_name("Serial number", ""));
    CHECK_FALSE(secret_by_name("Layer height", "layer_height"));
    CHECK_FALSE(secret_by_name("Host name", "print_host"));
    CHECK_FALSE(secret_by_name("Printer name", ""));
}

TEST_CASE("Mcp: a text field of a 3D view panel is a secret by its kind or its name", "[Mcp][Edge]")
{
    CHECK(secret_input("input_secret", "", "##field"));
    CHECK(secret_input("input", "", "Access code##dialog"));
    CHECK(secret_input("input", "api_key", "##field"));
    CHECK(secret_input("input_multiline", "", "##token"));
    CHECK_FALSE(secret_input("input", "position_x", "##position_x"));
    CHECK_FALSE(secret_input("input_multiline", "", "##Text"));
    CHECK_FALSE(secret_input("", "", "Get token")); // a button is no field
}

TEST_CASE("Mcp: a field that holds a secret shows no value", "[Mcp][Edge]")
{
    // Starting wx sets the process locale from the environment (on macOS LC_CTYPE becomes UTF-8, where
    // std::isalnum(0xC3) is true), which changes what the cases after this one see. The locale this case found
    // is put back when it ends, however it ends.
    struct LocaleGuard
    {
        std::string saved;
        LocaleGuard()
        {
            const char* now = std::setlocale(LC_ALL, nullptr);
            saved           = now != nullptr ? now : "C";
        }
        ~LocaleGuard() { std::setlocale(LC_ALL, saved.c_str()); }
    } locale_guard;
    PlainWxApp wx_app;
    auto* frame    = new wxFrame(nullptr, wxID_ANY, "t");
    auto* plain    = new wxTextCtrl(frame, wxID_ANY, "0.2", wxPoint(200, 0), wxSize(80, 24));
    auto* password = new wxTextCtrl(frame, wxID_ANY, "hunter2", wxPoint(200, 40), wxSize(80, 24), wxTE_PASSWORD);
    auto* named    = new wxTextCtrl(frame, wxID_ANY, "abc123", wxPoint(200, 80), wxSize(80, 24), 0, wxDefaultValidator, kSecretField);
    // A plain field whose row calls it an access code, as the printer dialogs lay theirs out.
    new wxStaticText(frame, wxID_ANY, "Access code", wxPoint(0, 124), wxSize(150, 20));
    auto* by_label = new wxTextCtrl(frame, wxID_ANY, "12345678", wxPoint(200, 120), wxSize(80, 24));

    CHECK(value_of(plain) == "0.2");
    CHECK_FALSE(holds_secret(plain));
    for (wxTextCtrl* field : {password, named, by_label}) {
        CHECK(holds_secret(field));
        CHECK(value_of(field).empty());
    }
    CHECK(kind_of(password) == "text");
    frame->Destroy();
}

// ---- phase 3b: dialogs ------------------------------------------------------------------------

namespace {

struct McpLocaleGuard
{
    std::string saved;
    McpLocaleGuard()
    {
        const char* now = std::setlocale(LC_ALL, nullptr);
        saved           = now != nullptr ? now : "C";
    }
    ~McpLocaleGuard() { std::setlocale(LC_ALL, saved.c_str()); }
};

} // namespace

TEST_CASE("A window test case leaves no wx app behind", "[PlainWxApp]")
{
    McpLocaleGuard   locale_guard;
    const auto* const before = wxApp::GetInstance();
    {
        PlainWxApp wx_app;
        REQUIRE(wxApp::GetInstance() != nullptr);
        CHECK(wxApp::GetInstance() != before);
    }
    CHECK(wxApp::GetInstance() == before);
    CHECK(before == nullptr); // nor did a case before this one
}

TEST_CASE("Mcp: a button name stands for its standard id", "[Mcp][Edge]")
{
    CHECK(standard_dialog_button("ok") == wxID_OK);
    CHECK(standard_dialog_button("OK") == wxID_OK);
    CHECK(standard_dialog_button("yes") == wxID_YES);
    CHECK(standard_dialog_button("no") == wxID_NO);
    CHECK(standard_dialog_button("cancel") == wxID_CANCEL);
    CHECK(standard_dialog_button("close") == wxID_CLOSE);
    CHECK(standard_dialog_button("apply") == wxID_APPLY);
    CHECK(standard_dialog_button("save") == wxID_SAVE);
    CHECK(standard_dialog_button("15100") == 15100);
    CHECK(standard_dialog_button("Discard") == wxID_NONE);
    CHECK(standard_dialog_button("") == wxID_NONE);
    CHECK(standard_dialog_button("12345678901234567890") == wxID_NONE);
}

TEST_CASE("Mcp: a toolbar's buttons are listed with label and state; its spacers and labels are not", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    PlainWxApp wx_app;
    // The frame is made and never shown, and the bar is not laid out: only what the items hold is read.
    auto* frame = new wxFrame(nullptr, wxID_ANY, "t");
    auto* bar   = new wxAuiToolBar(frame, wxID_ANY);
    const int file_id = 3101, calib_id = 3102;
    bar->AddSpacer(5);
    bar->AddTool(file_id, "File", wxNullBitmap);
    bar->AddSeparator();
    bar->AddTool(wxID_SAVE, "", wxNullBitmap);
    bar->AddTool(wxID_UNDO, "", wxNullBitmap);
    bar->AddTool(calib_id, "Calibration", wxNullBitmap, "Calibrate the printer");
    bar->AddStretchSpacer(1);
    bar->AddLabel(3103, "Untitled", 100);
    bar->AddTool(3104, "", wxNullBitmap);
    bar->AddTool(wxID_CLOSE_FRAME, "", wxNullBitmap);
    bar->EnableTool(wxID_UNDO, false);
    bar->EnableTool(calib_id, false);

    CHECK(kind_of(bar) == "toolbar");
    CHECK(shown_of(frame) == Shown::Visible); // a window itself: nothing above it clips it
    CHECK(shown_of(nullptr) == Shown::OffScreen);

    const std::vector<ToolbarItem> items = toolbar_items(*bar);
    REQUIRE(items.size() == 6);
    CHECK((items[0].label == "File" && items[0].name.empty() && items[0].id == file_id && items[0].enabled));
    CHECK((items[1].label.empty() && items[1].name == "save" && items[1].enabled));
    CHECK((items[2].name == "undo" && !items[2].enabled));
    CHECK((items[3].label == "Calibration" && items[3].tip == "Calibrate the printer" && !items[3].enabled));
    // A button without a label that wx has no id for is named by its number.
    CHECK((items[4].label.empty() && items[4].name == "tool3104" && items[4].enabled));
    CHECK(items[5].name == "close");
    for (const ToolbarItem& item : items)
        CHECK(item.checked == -1); // plain buttons: none is a check or radio button

    bar->EnableTool(wxID_UNDO, true);
    CHECK(toolbar_items(*bar)[2].enabled);
    frame->Destroy();
}

TEST_CASE("Mcp: a file or folder picker is one the tracker holds; other dialogs are not", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    PlainWxApp wx_app;
    ModalTracker modals;
    // The dialogs are made and never shown: nothing here calls ShowModal().
    wxFileDialog file(nullptr, "Save as");
    wxDirDialog  folder(nullptr, "Choose a folder");
    wxDialog     plain(nullptr, wxID_ANY, "Plain");
    CHECK(is_picker(&file));
    CHECK(is_picker(&folder));
    CHECK_FALSE(is_picker(&plain));
    CHECK(is_native_dialog(&file));
    CHECK_FALSE(is_native_dialog(&plain));
    // A picker has no buttons to press: dialog_answer hands it a path or cancels it (mcp_held_tests.cpp).
    CHECK(dialog_buttons(&file).empty());
    CHECK(resolve_dialog_button(&file, "ok") == wxID_NONE);
    CHECK(press_dialog_button(&file, wxID_OK, modals) == DialogPress::Missing);
    CHECK(press_dialog_button(&file, wxID_CANCEL, modals) == DialogPress::Missing);
}

TEST_CASE("Mcp: a dialog's button is pressed through its own handler, and a disabled one is not", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    PlainWxApp wx_app;
    ModalTracker modals;
    wxDialog dialog(nullptr, wxID_ANY, "Unsaved changes");
    auto*    save    = new wxButton(&dialog, wxID_SAVE, "&Save");
    auto*    discard = new wxButton(&dialog, 15100, "Do&n't save");
    auto*    apply   = new wxButton(&dialog, wxID_APPLY, "Apply");
    auto*    hidden  = new wxButton(&dialog, wxID_YES, "Yes");
    apply->Disable();
    hidden->Hide();
    int saved = 0, discarded = 0, applied = 0;
    save->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { ++saved; });
    discard->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { ++discarded; });
    apply->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { ++applied; });

    const json buttons = dialog_buttons(&dialog);
    REQUIRE(buttons.size() == 3); // the hidden one is not listed
    CHECK(buttons[0] == json{{"id", wxID_SAVE}, {"label", "Save"}, {"enabled", true}});
    CHECK(buttons[1] == json{{"id", 15100}, {"label", "Don't save"}, {"enabled", true}});
    CHECK(buttons[2]["enabled"] == false);

    CHECK(resolve_dialog_button(&dialog, "save") == wxID_SAVE);
    CHECK(resolve_dialog_button(&dialog, "don't save") == 15100);
    CHECK(resolve_dialog_button(&dialog, "15100") == 15100);
    CHECK(resolve_dialog_button(&dialog, "yes") == wxID_NONE); // hidden
    CHECK(resolve_dialog_button(&dialog, "ok") == wxID_NONE);

    CHECK(press_dialog_button(&dialog, 15100, modals) == DialogPress::Pressed);
    CHECK(discarded == 1);
    CHECK(saved == 0);
    CHECK(press_dialog_button(&dialog, wxID_APPLY, modals) == DialogPress::Disabled);
    CHECK(applied == 0);
    CHECK(press_dialog_button(&dialog, wxID_YES, modals) == DialogPress::Missing);
    // Not modal here, so cancel has no dialog loop to end.
    CHECK(press_dialog_button(&dialog, wxID_CANCEL, modals) == DialogPress::Missing);
}

TEST_CASE("Mcp: our own button is pressed as by a mouse: down, up, and one click", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    PlainWxApp wx_app;
    ModalTracker modals;
    wxDialog dialog(nullptr, wxID_ANY, "Cold nozzle");
    // One acts on the click, one on the mouse going down and keeps the event to itself, as some of the app's do.
    auto* click = new ::Button(&dialog, "Confirm");
    auto* down  = new ::Button(&dialog, "Still load");
    int   clicks = 0, downs = 0, ups = 0, down_clicks = 0;
    click->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { ++clicks; });
    down->Bind(wxEVT_LEFT_DOWN, [&](wxMouseEvent&) { ++downs; });
    down->Bind(wxEVT_LEFT_UP, [&](wxMouseEvent& event) { ++ups; event.Skip(); });
    down->Bind(wxEVT_BUTTON, [&](wxCommandEvent&) { ++down_clicks; });

    press_button(click, modals);
    CHECK(clicks == 1);
    CHECK_FALSE(click->HasCapture());
    CHECK(press_dialog_button(&dialog, down->GetId(), modals) == DialogPress::Pressed);
    CHECK(downs == 1);
    CHECK(ups == 1);
    CHECK(down_clicks == 0);
    CHECK(clicks == 1);
}

TEST_CASE("Mcp: a dialog asked to close gets its own close handler, which may refuse", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    PlainWxApp wx_app;
    // Never shown: closing only hands the close event to the dialog.
    wxDialog dialog(nullptr, wxID_ANY, "Keeps its size");
    int      asked  = 0;
    bool     refuse = true;
    dialog.Bind(wxEVT_CLOSE_WINDOW, [&](wxCloseEvent& event) {
        ++asked;
        if (refuse && event.CanVeto())
            event.Veto();
    });
    CHECK_FALSE(close_dialog_as_its_close_box(&dialog));
    CHECK(asked == 1);
    refuse = false;
    CHECK(close_dialog_as_its_close_box(&dialog));
    CHECK(asked == 2);

    // A dialog without a close handler: wx's own handling takes the close and refuses nothing. (What answer a
    // dialog that is not shown is left with differs by platform, so it is not asked here.)
    wxDialog plain(nullptr, wxID_ANY, "Plain");
    CHECK(close_dialog_as_its_close_box(&plain));
    CHECK_FALSE(close_dialog_as_its_close_box(nullptr));
}
