#include <catch2/catch.hpp>

// Edge: the popup menus and file pickers a test copy holds instead of drawing (AgentMenu.hpp, AgentPicker.hpp,
// Mcp/ModalTracker). In agent test mode each waits in a loop of ours until a command answers it; outside the mode
// nothing is held and wx's own functions run. No menu and no picker is ever drawn here.

#include "plain_wx_app.hpp"

#include "slic3r/GUI/AgentMenu.hpp"
#include "slic3r/GUI/AgentPicker.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/MenuWalk.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/evtloop.h>
#include <wx/filedlg.h>
#include <wx/frame.h>
#include <wx/menu.h>
#include <wx/panel.h>

#include <nlohmann/json.hpp>

#include <boost/filesystem.hpp>

#include <functional>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;
using nlohmann::json;

namespace {

// Notes what reaches wx's own popup, which draws nothing here.
class MenuPanel : public wxPanel
{
public:
    using wxPanel::wxPanel;
    int drawn = 0;

protected:
    bool DoPopupMenu(wxMenu*, int, int) override
    {
        ++drawn;
        return true;
    }
};

struct Window
{
    wxFrame*   frame = new wxFrame(nullptr, wxID_ANY, "Held"); // never shown
    MenuPanel* panel = new MenuPanel(frame, wxID_ANY);
    ~Window() { delete frame; }
};

// Runs `fn` once the loop of the menu or picker about to be held is running.
void once_held(std::function<void()> fn) { wxTheApp->CallAfter(std::move(fn)); }

std::string code_of(const std::function<void()>& fn)
{
    try {
        fn();
    } catch (const ToolFailure& failure) {
        return failure.details.value("code", std::string("no code"));
    }
    return {};
}

wxString temp_path(const char* name)
{
    return wxString::FromUTF8((boost::filesystem::temp_directory_path() / name).string().c_str());
}

} // namespace

TEST_CASE("Mcp: a menu waits for a command, which reads it and picks from it", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests on;
    ModalTracker                  modals;
    Window                        window;

    wxMenu menu;
    int    hits = 0, check_event = -1;
    auto*  sub = new wxMenu();
    sub->Append(5001, "T1");
    sub->Append(5002, "T2");
    menu.AppendSubMenu(sub, "Print &on");
    menu.Append(5003, "Greyed")->Enable(false);
    menu.AppendCheckItem(5004, "Shown");
    menu.Bind(wxEVT_MENU, [&hits](wxCommandEvent& e) { hits = e.GetId(); }, 5002);
    menu.Bind(wxEVT_MENU, [&check_event](wxCommandEvent& e) { check_event = e.IsChecked() ? 1 : 0; }, 5004);

    json          seen, entries;
    std::string   guard, disabled, missing, submenu;
    std::uint64_t serial = 0;
    once_held([&] {
        REQUIRE(modals.menu() == &menu);
        CHECK(modals.held());
        CHECK_FALSE(modals.in_dialog());
        CHECK(modals.top() == nullptr);
        CHECK(AgentMenu::holding());
        serial = modals.top_serial();
        seen   = modals.snapshot();
        guard  = code_of([&] { modals.require_not_held(); });
        const ContextMenuWalk walk = walk_context_menu(menu);
        entries  = menu_entries_json(walk);
        disabled = code_of([&] { pick_menu_entry(walk, "Greyed"); });
        missing  = code_of([&] { pick_menu_entry(walk, "Nothing"); });
        submenu  = code_of([&] { pick_menu_entry(walk, "Print on"); });
        CHECK_FALSE(modals.answer_menu(serial + 1, "Shown"));
        CHECK(modals.answer_menu(serial, pick_menu_entry(walk, "print on>t2").path));
        CHECK(hits == 0); // the pick is only noted here; the event is sent on the opener's stack
    });
    CHECK(popup_menu(window.panel, &menu));
    CHECK(hits == 5002);
    CHECK(window.panel->drawn == 0);
    CHECK_FALSE(modals.any_open());
    CHECK_FALSE(AgentMenu::holding());

    REQUIRE(seen.size() == 1);
    CHECK(seen[0].value("menu", false));
    CHECK(guard == "menu_open");
    CHECK(disabled == "disabled");
    CHECK(missing == "no_such_entry");
    CHECK(submenu == "invalid_argument");
    REQUIRE(entries.size() == 5);
    CHECK(entries[0]["kind"] == "menu");
    CHECK(entries[3]["enabled"] == false);
    CHECK(entries[4]["checked"] == false);

    // A check entry turns, and its event says so.
    once_held([&] { modals.answer_menu(modals.top_serial(), "Shown"); });
    popup_menu(window.panel, &menu);
    CHECK(check_event == 1);
    CHECK(menu.IsChecked(5004));

    // Dismissed: nothing is sent.
    hits = 0;
    once_held([&] { modals.answer_menu(modals.top_serial(), ""); });
    popup_menu(window.panel, &menu);
    CHECK(hits == 0);

    // The other way to open one answers with the id.
    once_held([&] { modals.answer_menu(modals.top_serial(), "Print on>T1"); });
    CHECK(popup_menu_selection(window.panel, menu) == 5001);
    once_held([&] { modals.release_holds(); });
    CHECK(popup_menu_selection(window.panel, menu) == wxID_NONE);
}

TEST_CASE("Mcp: a menu held over another is answered first, and stopping lets both go", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests on;
    ModalTracker                  modals;
    Window                        window;
    wxMenu                        outer, inner;
    outer.Append(5101, "Outer");
    inner.Append(5102, "Inner");

    std::vector<std::string> order;
    once_held([&] {
        once_held([&] {
            CHECK(modals.menu() == &inner);
            CHECK(modals.holds() == 2);
            CHECK(modals.release_holds(true) == 2);
        });
        popup_menu(window.panel, &inner);
        order.push_back("inner");
    });
    popup_menu(window.panel, &outer);
    order.push_back("outer");
    CHECK(order == std::vector<std::string>{"inner", "outer"});
    CHECK_FALSE(modals.any_open());

    // Released for good: the next one is dismissed at once.
    popup_menu(window.panel, &outer);
    wxFileDialog file(window.frame, "Open");
    CHECK(file.ShowModal() == wxID_CANCEL);
    CHECK(window.panel->drawn == 0);
}

// As in the app, whose main loop runs under every hold.
TEST_CASE("Mcp: menus held under a main loop are let go and the main loop goes on", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests on;
    ModalTracker                  modals;
    Window                        window;
    wxMenu                        outer, inner;
    outer.Append(5111, "Outer");
    inner.Append(5112, "Inner");

    std::vector<std::string> order;
    wxGUIEventLoop           main_loop;
    once_held([&] {
        once_held([&] {
            once_held([&] {
                CHECK(modals.holds() == 2);
                CHECK(modals.release_holds() == 2);
            });
            popup_menu(window.panel, &inner);
            order.push_back("inner");
        });
        popup_menu(window.panel, &outer);
        order.push_back("outer");
        once_held([&] {
            order.push_back("main");
            main_loop.ScheduleExit();
        });
    });
    main_loop.Run();
    CHECK(order == std::vector<std::string>{"inner", "outer", "main"});
    CHECK_FALSE(modals.any_open());
}

TEST_CASE("Mcp: a held menu answered while a loop of another kind runs over it goes once that loop ends", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests on;
    ModalTracker                  modals;
    Window                        window;
    wxMenu                        menu;
    menu.Append(5121, "Entry");
    int hits = 0;
    menu.Bind(wxEVT_MENU, [&hits](wxCommandEvent&) { ++hits; });

    once_held([&] {
        wxGUIEventLoop other;
        once_held([&] {
            CHECK(modals.answer_menu(modals.top_serial(), "Entry"));
            other.ScheduleExit();
        });
        other.Run();
        CHECK(hits == 0); // the menu's opener has not had control back yet
    });
    popup_menu(window.panel, &menu);
    CHECK(hits == 1);
    CHECK_FALSE(modals.any_open());
}

TEST_CASE("Mcp: a file picker waits for a path and gives its opener that path", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests on;
    ModalTracker                  modals;
    Window                        window;
    const wxString                one = temp_path("held_one.stl"), two = temp_path("held_two.stl");
    const std::string             one8(one.ToUTF8().data()), two8(two.ToUTF8().data());

    // Open, several files.
    wxFileDialog open(window.frame, "Pick models", "", "", "Models (*.stl;*.3mf)|*.stl;*.3mf|All files|*.*", wxFD_OPEN | wxFD_MULTIPLE);
    json         seen;
    std::string  guard;
    once_held([&] {
        const std::optional<PickerInfo> info = modals.picker();
        REQUIRE(info);
        CHECK(info->mode == PickerInfo::Mode::Open);
        CHECK(info->multiple);
        REQUIRE(info->filters.size() == 2);
        CHECK(info->filters[0].patterns == std::vector<std::string>{"*.stl", "*.3mf"});
        seen  = modals.snapshot();
        guard = code_of([&] { modals.require_not_held(); });
        CHECK_FALSE(modals.any_real_dialog());
        CHECK(modals.answer_picker(info->serial, {one8, two8}, 0));
        CHECK_FALSE(modals.answer_picker(info->serial, {two8}, 0)); // answered once
    });
    CHECK(open.ShowModal() == wxID_OK);
    wxArrayString paths;
    AgentPicker::picked_paths(open, paths);
    REQUIRE(paths.size() == 2);
    CHECK(paths[0] == one);
    CHECK(paths[1] == two);
    CHECK(guard == "picker_open");
    REQUIRE(seen.size() == 1);
    CHECK(seen[0]["picker"]["mode"] == "open");
    CHECK(seen[0]["native"] == false);
    CHECK(seen[0]["buttons"].size() == 1);

    // Save, with the name it starts with.
    wxFileDialog save(window.frame, "Save as", "", "plate.stl", "STL|*.stl", wxFD_SAVE);
    once_held([&] {
        const std::optional<PickerInfo> info = modals.picker();
        REQUIRE(info);
        CHECK(info->mode == PickerInfo::Mode::Save);
        CHECK(info->file_name == "plate.stl");
        modals.answer_picker(info->serial, {one8}, 0);
    });
    CHECK(save.ShowModal() == wxID_OK);
    CHECK(save.GetPath() == one);
    CHECK(save.GetFilename() == "held_one.stl");

    // Folder.
    const wxString folder8 = wxString::FromUTF8(boost::filesystem::temp_directory_path().string().c_str());
    wxDirDialog    folder(window.frame, "Pick a folder");
    once_held([&] {
        const std::optional<PickerInfo> info = modals.picker();
        REQUIRE(info);
        CHECK(info->mode == PickerInfo::Mode::Folder);
        modals.answer_picker(info->serial, {std::string(folder8.ToUTF8().data())}, -1);
    });
    CHECK(folder.ShowModal() == wxID_OK);

    // Cancelled.
    once_held([&] { modals.answer_picker(modals.top_serial(), {}, -1); });
    CHECK(save.ShowModal() == wxID_CANCEL);
    CHECK_FALSE(modals.any_open());
}

TEST_CASE("Mcp: a picker whose file sets what no command sets says so", "[Mcp][Edge][held]")
{
    using Kind = AgentPicker::Purpose::Kind;
    CHECK_FALSE(purpose_refusal({}));
    CHECK(purpose_refusal({Kind::Setting, "printhost_cafile"}).code == "refused_key");
    CHECK_FALSE(purpose_refusal({Kind::Setting, "layer_height"}));
    CHECK(purpose_refusal({Kind::Program, "a resource package"}).code == "refused_file");
    CHECK_FALSE(purpose_refusal({Kind::Presets, ""})); // judged by the file's keys

    CHECK(AgentPicker::purpose().kind == Kind::Any);
    {
        AgentPicker::Scope outer(Kind::Setting, "printhost_cafile");
        {
            AgentPicker::Scope inner(Kind::Presets);
            CHECK(AgentPicker::purpose().kind == Kind::Presets);
        }
        CHECK(AgentPicker::purpose().what == "printhost_cafile");
    }
    CHECK(AgentPicker::purpose().kind == Kind::Any);
}

TEST_CASE("Mcp: outside agent test mode a menu is wx's own and nothing is held", "[Mcp][Edge][held]")
{
    PlainWxApp                    wx_app;
    AgentTestMode::ScopedForTests off(false);
    Window                        window;
    wxMenu                        menu;
    menu.Append(5201, "Entry");
    int hits = 0;
    menu.Bind(wxEVT_MENU, [&hits](wxCommandEvent&) { ++hits; });

    CHECK(popup_menu(window.panel, &menu));
    CHECK(window.panel->drawn == 1);
    popup_menu_selection(window.panel, menu);
    CHECK(window.panel->drawn == 2);
    CHECK(hits == 0);
    CHECK_FALSE(AgentMenu::holding());

    // Even with a tracker about, none is held and none is answered.
    ModalTracker modals;
    popup_menu(window.panel, &menu);
    CHECK(window.panel->drawn == 3);
    CHECK(modals.hold_menu(*window.panel, menu) == nullptr);
    CHECK_FALSE(modals.answer_menu(1, "Entry"));
    CHECK_FALSE(modals.answer_picker(1, {"x"}, 0));
    // The list of picked files is the dialog's own.
    wxFileDialog  file(window.frame, "Open", "", "", "*.*", wxFD_OPEN | wxFD_MULTIPLE);
    wxArrayString mine, paths;
    mine.Add("x");
    AgentPicker::set_picked_paths(file, mine);
    AgentPicker::picked_paths(file, paths);
    CHECK(paths.empty());
}
