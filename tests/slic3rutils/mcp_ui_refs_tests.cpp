// MCP port phase 3, first slice (OrcaSlicer #17819): the snapshot text widget_list returns and the table of refs
// behind it. The cases are upstream's (tests/automation/test_mcp_ui.cpp) for the parts of UiRefs this slice uses;
// its cases for ImGui items, locators that act and web pages come with the slices that port those.

#include <catch2/catch.hpp>

#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/UiRefs.hpp"
#include "slic3r/GUI/Mcp/WindowNames.hpp"

#include <wx/app.h>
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
    if (wxApp::GetInstance() == nullptr) {
        wxApp::SetInstance(new wxApp());
        static wxChar  arg0[] = wxT("slic3rutils_tests");
        static wxChar* argv[] = {arg0, nullptr};
        static int     argc   = 1;
        REQUIRE(wxEntryStart(argc, argv));
    }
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

void ensure_wx_for_mcp_tests()
{
    if (wxApp::GetInstance() != nullptr)
        return;
    wxApp::SetInstance(new wxApp());
    static wxChar  arg0[] = wxT("slic3rutils_tests");
    static wxChar* argv[] = {arg0, nullptr};
    static int     argc   = 1;
    REQUIRE(wxEntryStart(argc, argv));
}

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

TEST_CASE("Mcp: a file or folder picker is one the tracker refuses to open; other dialogs are not", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    ensure_wx_for_mcp_tests();
    // The dialogs are made and never shown: nothing here calls ShowModal().
    wxFileDialog file(nullptr, "Save as");
    wxDirDialog  folder(nullptr, "Choose a folder");
    wxDialog     plain(nullptr, wxID_ANY, "Plain");
    CHECK(is_picker(&file));
    CHECK(is_picker(&folder));
    CHECK_FALSE(is_picker(&plain));
    CHECK(is_native_dialog(&file));
    CHECK_FALSE(is_native_dialog(&plain));
    // A picker has no buttons a command could press, and no press reaches it.
    CHECK(dialog_buttons(&file).empty());
    CHECK(resolve_dialog_button(&file, "ok") == wxID_NONE);
    CHECK(press_dialog_button(&file, wxID_OK) == DialogPress::Missing);
    CHECK(press_dialog_button(&file, wxID_CANCEL) == DialogPress::Missing);
}

TEST_CASE("Mcp: a dialog's button is pressed through its own handler, and a disabled one is not", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    ensure_wx_for_mcp_tests();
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

    CHECK(press_dialog_button(&dialog, 15100) == DialogPress::Pressed);
    CHECK(discarded == 1);
    CHECK(saved == 0);
    CHECK(press_dialog_button(&dialog, wxID_APPLY) == DialogPress::Disabled);
    CHECK(applied == 0);
    CHECK(press_dialog_button(&dialog, wxID_YES) == DialogPress::Missing);
    // Not modal here, so cancel has no dialog loop to end.
    CHECK(press_dialog_button(&dialog, wxID_CANCEL) == DialogPress::Missing);
}

TEST_CASE("Mcp: a dialog asked to close gets its own close handler, which may refuse", "[Mcp][Edge]")
{
    McpLocaleGuard locale_guard;
    ensure_wx_for_mcp_tests();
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

    // A dialog without a close handler: wx's own handling ends it as its Cancel button would.
    wxDialog plain(nullptr, wxID_ANY, "Plain");
    int      cancelled = 0;
    plain.Bind(wxEVT_BUTTON, [&](wxCommandEvent& event) {
        if (event.GetId() == wxID_CANCEL)
            ++cancelled;
    });
    close_dialog_as_its_close_box(&plain);
    CHECK(cancelled == 1);
    CHECK_FALSE(close_dialog_as_its_close_box(nullptr));
}
