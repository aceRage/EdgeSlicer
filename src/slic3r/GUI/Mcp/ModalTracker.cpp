#include "libslic3r/AsciiCtype.hpp"
#include "ModalTracker.hpp"

#include "McpPaths.hpp"
#include "McpSettingRules.hpp"
#include "MenuWalk.hpp"
#include "UiInvoker.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <wx/anybutton.h>
#include <wx/colordlg.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/event.h>
#include <wx/evtloop.h>
#include <wx/filefn.h>
#include <wx/filedlg.h>
#include <wx/fontdlg.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/string.h>
#include <wx/textentry.h>
#include <wx/utils.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <boost/log/trivial.hpp>

#ifdef _WIN32
#include <wx/msw/wrapwin.h>
#include <commctrl.h>
#include <cwchar>
#endif
#ifdef __APPLE__
#include "slic3r/GUI/Mcp/MacAgentApp.hpp"
#endif

#include <cctype>
#include <functional>

#ifndef _MSC_VER
#include <cxxabi.h>
#endif
#include <cstdlib>
#include <typeinfo>

#include <algorithm>
#include <iterator>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

ModalTracker::ModalTracker()
{
    Register();
    AgentMenu::set_host(this);
}

ModalTracker::~ModalTracker()
{
    release_holds(true);
    *m_alive = false;
    if (AgentMenu::host() == this)
        AgentMenu::set_host(nullptr);
    Unregister();
}

wxDialog* ModalTracker::top() const
{
    for (auto it = m_stack.rbegin(); it != m_stack.rend(); ++it)
        if (it->dialog != nullptr)
            return it->dialog;
    return nullptr;
}

bool ModalTracker::any_real_dialog() const
{
    return std::any_of(m_stack.begin(), m_stack.end(), [](const Entry& entry) { return entry.hold == nullptr; });
}

std::size_t ModalTracker::holds() const
{
    return std::size_t(std::count_if(m_stack.begin(), m_stack.end(), [](const Entry& entry) { return entry.hold != nullptr; }));
}

void ModalTracker::require_not_held() const
{
    if (!held())
        return;
    const json dialogs = snapshot();
    throw ToolFailure(open_dialog_message(dialogs), {{"code", m_stack.back().dialog == nullptr ? "menu_open" : "picker_open"}, {"dialogs", dialogs}});
}

std::uint64_t ModalTracker::serial(const wxDialog* dialog) const
{
    if (dialog == nullptr)
        return 0;
    for (const Entry& entry : m_stack)
        if (entry.dialog == dialog)
            return entry.serial;
    return 0;
}

std::vector<wxDialog*> ModalTracker::stack() const
{
    std::vector<wxDialog*> out;
    for (const Entry& entry : m_stack)
        if (entry.dialog != nullptr)
            out.push_back(entry.dialog);
    return out;
}

FileRefusal purpose_refusal(const AgentPicker::Purpose& purpose)
{
    using Kind = AgentPicker::Purpose::Kind;
    if (purpose.kind == Kind::Setting)
        if (const std::string cls = refused_write_class(purpose.what); !cls.empty())
            return {"refused_key", "The file picked here becomes the setting " + purpose.what + ", which no command sets: " + refused_class_reason(cls)};
    if (purpose.kind == Kind::Program)
        return {"refused_file", "No command picks a file here: it is " + purpose.what + ". Cancel it"};
    return {};
}

namespace {

std::string picker_text(const wxString& text) { return std::string(text.ToUTF8().data()); }

const char* mode_name(PickerInfo::Mode mode)
{
    return mode == PickerInfo::Mode::Open ? "open" : mode == PickerInfo::Mode::Save ? "save" : "folder";
}

json picker_json(const PickerInfo& info)
{
    json out{{"mode", mode_name(info.mode)}, {"multiple", info.multiple}, {"directory", info.directory}};
    if (!info.message.empty())
        out["message"] = info.message;
    if (info.mode != PickerInfo::Mode::Folder) {
        out["file_name"] = info.file_name;
        json types       = json::array();
        for (const PickerFilter& filter : info.filters)
            types.push_back({{"label", filter.label}, {"patterns", filter.patterns}});
        out["filters"] = std::move(types);
    }
    if (const FileRefusal refusal = purpose_refusal(info.purpose))
        out["refused"] = refusal.message;
    return out;
}

// What a picker asks for, read from the dialog wx was told to show.
PickerInfo picker_info(wxDialog& dialog)
{
    PickerInfo info;
    info.title   = picker_text(dialog.GetTitle());
    info.purpose = AgentPicker::purpose();
    if (auto* folder = dynamic_cast<wxDirDialog*>(&dialog)) {
        info.mode      = PickerInfo::Mode::Folder;
        info.message   = picker_text(folder->GetMessage());
        info.directory = folder->HasFlag(wxDD_MULTIPLE) ? std::string() : picker_text(folder->GetPath());
        return info;
    }
    auto& file     = dynamic_cast<wxFileDialog&>(dialog);
    info.mode      = file.HasFdFlag(wxFD_SAVE) ? PickerInfo::Mode::Save : PickerInfo::Mode::Open;
    info.multiple  = file.HasFdFlag(wxFD_MULTIPLE);
    info.message   = picker_text(file.GetMessage());
    info.directory = picker_text(file.GetDirectory());
    // GetFilename() answers nothing for a picker of several files, whose default name does not matter.
    info.file_name = info.multiple ? std::string() : picker_text(file.GetFilename());
    wxArrayString labels, patterns;
    wxParseCommonDialogsFilter(file.GetWildcard(), labels, patterns);
    for (std::size_t i = 0; i < patterns.size(); ++i)
        info.filters.push_back({picker_text(i < labels.size() ? labels[i] : patterns[i]), split_patterns(picker_text(patterns[i]))});
    return info;
}

// Hands the checked answer to the dialog, then reads it back: a dialog that gives its opener another path than the
// checked one is cancelled.
bool give_answer(wxDialog& dialog, const PickerInfo& info, const std::vector<std::string>& paths, int filter)
{
    const wxString first = wxString::FromUTF8(paths.front().c_str());
    const auto     same  = [&paths](const wxString& got) {
        return path_compare_key(path_from_utf8(picker_text(got))) == path_compare_key(path_from_utf8(paths.front()));
    };
    if (auto* folder = dynamic_cast<wxDirDialog*>(&dialog)) {
        folder->SetPath(first);
        return !folder->HasFlag(wxDD_MULTIPLE) && same(folder->GetPath());
    }
    auto& file = dynamic_cast<wxFileDialog&>(dialog);
    file.SetPath(first);
    if (filter >= 0 && filter < int(info.filters.size()))
        file.SetFilterIndex(filter);
    wxArrayString all;
    for (const std::string& path : paths)
        all.Add(wxString::FromUTF8(path.c_str()));
    AgentPicker::set_picked_paths(file, all);
    return info.multiple || (same(file.GetPath()) && same(file.GetDirectory() + wxFILE_SEP_PATH + file.GetFilename()));
}

} // namespace

json ModalTracker::snapshot() const
{
    json out = json::array();
    for (const Entry& entry : m_stack) {
        if (entry.dialog == nullptr) {
            json      menu{{"id", entry.serial}, {"title", ""}, {"class", "wxMenu"}, {"shown", true}, {"native", false},
                           {"buttons", json::array()}, {"menu", true}};
            wxWindow* from = entry.hold->window.get();
            if (from != nullptr) {
                menu["opened_by"] = {{"class", class_name(from)}};
                if (const std::string label = picker_text(wxStripMenuCodes(from->GetLabel())); !label.empty() && dynamic_cast<wxTextEntry*>(from) == nullptr)
                    menu["opened_by"]["label"] = label;
            }
            out.push_back(std::move(menu));
            continue;
        }
        const wxClassInfo* info = entry.dialog->GetClassInfo();
        json               line{{"id", entry.serial},
                                {"title", picker_text(entry.dialog->GetTitle())},
                                {"class", info != nullptr ? picker_text(info->GetClassName()) : std::string()},
                                {"shown", entry.hold != nullptr || entry.dialog->IsShown()},
                                {"native", entry.hold == nullptr && is_native_dialog(entry.dialog)},
                                {"buttons", dialog_buttons(entry.dialog)}};
        if (entry.hold != nullptr) {
            line["buttons"] = json::array({{{"id", int(wxID_CANCEL)}, {"label", "Cancel"}, {"enabled", true}}});
            line["picker"]  = picker_json(entry.hold->picker);
        }
        out.push_back(std::move(line));
    }
    return out;
}

// ---- held pickers and menus -------------------------------------------------------------------

namespace {

// The loop of one hold. It ends once the hold is answered, whatever loop ran over it when the answer came.
//
// ScheduleExit() alone does not see to that on macOS: there the outermost loop waits in [NSApp run], and asking it to
// exit while another loop runs over it only sets a flag that [NSApp run] never reads. So an answered hold asks again
// when its own loop is back and about to wait. (Under the app's main loop a hold is never the outermost.)
class HoldLoop : public wxGUIEventLoop
{
public:
    explicit HoldLoop(const bool& answered) : m_answered(answered) {}

    bool ProcessIdle() override
    {
        if (!m_answered)
            return wxGUIEventLoop::ProcessIdle();
        ScheduleExit();
        return false;
    }

private:
    const bool& m_answered; // Hold::answered, which outlives the loop
};

} // namespace

bool ModalTracker::run_hold(Hold& hold, wxDialog* dialog)
{
    if (m_no_more_holds)
        return true; // unanswered: cancelled
    const std::shared_ptr<bool> alive  = m_alive;
    const std::uint64_t         serial = m_next++;
    hold.picker.serial                 = serial;
    m_stack.push_back({dialog, serial, &hold});
    AgentMenu::set_holding(+1);
    const auto leave = [this, alive, serial] {
        AgentMenu::set_holding(-1);
        if (!*alive)
            return;
        m_stack.erase(std::remove_if(m_stack.begin(), m_stack.end(), [serial](const Entry& e) { return e.serial == serial; }), m_stack.end());
        publish();
    };
    publish();
    try {
        HoldLoop loop(hold.answered);
        hold.loop = &loop;
        // One run: a loop something else ended counts as no answer, as when the system's own menu is taken away.
        loop.Run();
        hold.loop = nullptr;
    } catch (...) {
        hold.loop = nullptr;
        leave();
        throw;
    }
    leave();
    return *alive;
}

void ModalTracker::answer(Hold& hold)
{
    hold.answered = true;
    // Not Exit(): a loop that runs inside this one may be the active one now.
    if (hold.loop != nullptr)
        hold.loop->ScheduleExit();
}

int ModalTracker::hold_picker(wxDialog& dialog)
{
    AgentPicker::forget_picked_paths();
    Hold hold;
    hold.picker = picker_info(dialog);
    BOOST_LOG_TRIVIAL(info) << "MCP: a " << mode_name(hold.picker.mode) << " picker waits for an answer: " << hold.picker.title;
    if (!run_hold(hold, &dialog) || !hold.answered || hold.paths.empty())
        return wxID_CANCEL;
    if (!give_answer(dialog, hold.picker, hold.paths, hold.filter)) {
        AgentPicker::forget_picked_paths();
        BOOST_LOG_TRIVIAL(warning) << "MCP: a picker did not take the checked path and was cancelled";
        return wxID_CANCEL;
    }
    return wxID_OK;
}

wxMenuItem* ModalTracker::hold_menu(wxWindow& window, wxMenu& menu)
{
    if (!Slic3r::AgentTestMode::enabled())
        return nullptr;
    Hold hold;
    hold.menu   = &menu;
    hold.window = &window;
    if (!run_hold(hold, nullptr) || !hold.answered || hold.entry.empty() || hold.window.get() == nullptr)
        return nullptr;
    // Looked up again: what ran in the loop may have changed the menu since the entry was picked.
    return find_menu_item_by_path(menu, hold.entry);
}

std::optional<PickerInfo> ModalTracker::picker() const
{
    if (!held() || m_stack.back().dialog == nullptr || m_stack.back().hold->answered)
        return std::nullopt;
    return m_stack.back().hold->picker;
}

bool ModalTracker::answer_picker(std::uint64_t serial, std::vector<std::string> paths, int filter)
{
    if (!Slic3r::AgentTestMode::enabled() || !picker() || m_stack.back().serial != serial)
        return false;
    Hold& hold  = *m_stack.back().hold;
    hold.paths  = std::move(paths);
    hold.filter = filter;
    answer(hold);
    return true;
}

wxMenu* ModalTracker::menu() const
{
    return held() && m_stack.back().dialog == nullptr && !m_stack.back().hold->answered ? m_stack.back().hold->menu : nullptr;
}

wxWindow* ModalTracker::menu_window() const { return menu() != nullptr ? m_stack.back().hold->window.get() : nullptr; }

bool ModalTracker::answer_menu(std::uint64_t serial, std::string path)
{
    if (!Slic3r::AgentTestMode::enabled() || menu() == nullptr || m_stack.back().serial != serial)
        return false;
    Hold& hold = *m_stack.back().hold;
    hold.entry = std::move(path);
    answer(hold);
    return true;
}

std::size_t ModalTracker::release_holds(bool for_good)
{
    m_no_more_holds = m_no_more_holds || for_good;
    std::size_t count = 0;
    for (auto it = m_stack.rbegin(); it != m_stack.rend(); ++it)
        if (it->hold != nullptr) {
            it->hold->paths.clear();
            it->hold->entry.clear();
            answer(*it->hold);
            ++count;
        }
    return count;
}

int ModalTracker::Enter(wxDialog* dialog)
{
    // A file or folder picker is never drawn in a test copy: a command answers it, or cancels it. The check is of the
    // dialog's class, so it holds for every picker, whatever opened it.
    if (is_picker(dialog) && Slic3r::AgentTestMode::enabled())
        return hold_picker(*dialog);
    m_stack.push_back({dialog, m_next++});
    // Before the dialog's loop starts: a system message box holds the UI thread from here on some platforms.
    publish();
#ifdef __APPLE__
    // Never visible on the owner's screen (a message box the system draws is hidden as it is ordered in).
    if (!is_native_dialog(dialog))
        mac_agent_hide_window(*dialog);
#endif
    return wxID_NONE;
}

nlohmann::json ModalTracker::published() const
{
    std::lock_guard<std::mutex> lock(m_published_mutex);
    return m_published;
}

void ModalTracker::publish()
{
    json now = snapshot();
    std::lock_guard<std::mutex> lock(m_published_mutex);
    m_published = std::move(now);
}

void ModalTracker::Exit(wxDialog* dialog)
{
    // Dialogs close innermost first, but one closed out of turn must not leave the stack wrong.
    const auto it = std::find_if(m_stack.rbegin(), m_stack.rend(), [dialog](const Entry& entry) { return entry.dialog == dialog; });
    if (it != m_stack.rend())
        m_stack.erase(std::next(it).base());
    publish();
}

bool is_picker(wxDialog* dialog)
{
    return dynamic_cast<wxFileDialog*>(dialog) != nullptr || dynamic_cast<wxDirDialog*>(dialog) != nullptr;
}

bool is_native_dialog(wxDialog* dialog)
{
    return is_picker(dialog) || dynamic_cast<wxMessageDialog*>(dialog) != nullptr || dynamic_cast<wxColourDialog*>(dialog) != nullptr ||
           dynamic_cast<wxFontDialog*>(dialog) != nullptr;
}

namespace {

std::string lower_ascii(std::string s)
{
    for (char& c : s)
        c = Slic3r::ascii_tolower(c);
    return s;
}

std::string button_label(wxWindow* button)
{
    wxString label = wxStripMenuCodes(button->GetLabel());
    label.Trim().Trim(false);
    return std::string(label.ToUTF8().data());
}

// A dialog's shown buttons, in the order the window tree holds them: wx's own and ours (Widgets/Button, which is
// a StaticBox that sends the same click event), told by class name so this file needs no widget header.
std::vector<wxWindow*> shown_buttons(wxDialog* dialog)
{
    std::vector<wxWindow*> out;
    if (dialog == nullptr || is_native_dialog(dialog))
        return out;
    std::function<void(wxWindow*)> visit = [&](wxWindow* parent) {
        for (wxWindow* child : parent->GetChildren()) {
            if (child->IsTopLevel() || !child->IsShown())
                continue;
            const std::string cls = class_name(child);
            if (dynamic_cast<wxAnyButton*>(child) != nullptr || cls == "Button" || cls == "Slic3r::GUI::Button") {
                // A toggle (our CheckBox and SwitchButton are bitmap toggles) is no button to answer with.
                const wxClassInfo* info = child->GetClassInfo();
                const std::string  wx   = info != nullptr ? std::string(wxString(info->GetClassName()).ToUTF8().data()) : std::string();
                if (wx.find("Toggle") == std::string::npos)
                    out.push_back(child);
                continue;
            }
            visit(child);
        }
    };
    visit(dialog);
    return out;
}

} // namespace

int standard_dialog_button(const std::string& button)
{
    const std::string name = lower_ascii(button);
    if (name == "yes")
        return wxID_YES;
    if (name == "no")
        return wxID_NO;
    if (name == "ok")
        return wxID_OK;
    if (name == "cancel")
        return wxID_CANCEL;
    if (name == "close")
        return wxID_CLOSE;
    if (name == "apply")
        return wxID_APPLY;
    if (name == "save")
        return wxID_SAVE;
    if (!name.empty() && name.size() < 9 && std::all_of(name.begin(), name.end(), [](unsigned char c) { return Slic3r::is_ascii_digit(c); }))
        return std::atoi(name.c_str());
    return wxID_NONE;
}

json message_box_buttons(wxDialog* dialog)
{
    json out = json::array();
#if defined(_WIN32) || defined(__APPLE__)
    // wxMessageDialog only, the class is_native_dialog() names: a generic or rich message dialog derives from the same
    // base but is a wx dialog with wx buttons, read and pressed as any other.
    const wxMessageDialogBase* box = dynamic_cast<wxMessageDialog*>(dialog);
    if (box == nullptr)
        return out;
    auto add = [&out](int id, const wxString& label) {
        wxString text = wxStripMenuCodes(label);
        text.Trim().Trim(false);
        out.push_back({{"id", id}, {"label", std::string(text.ToUTF8().data())}, {"enabled", true}});
    };
    // The buttons wx gives the box for its style. A Help button is left out: it shows help without closing the box.
    const long style = box->GetMessageDialogStyle();
    if (style & wxYES_NO) {
        add(wxID_YES, box->GetYesLabel());
        add(wxID_NO, box->GetNoLabel());
    } else
        add(wxID_OK, box->GetOKLabel());
    if (style & wxCANCEL)
        add(wxID_CANCEL, box->GetCancelLabel());
#else
    (void) dialog;
#endif
    return out;
}

namespace {

bool has_box_button(wxDialog* dialog, int id)
{
    const json buttons = message_box_buttons(dialog);
    return std::any_of(buttons.begin(), buttons.end(), [id](const json& b) { return b["id"].get<int>() == id; });
}

#ifdef _WIN32
// Whether `hwnd` is a shown, enabled dialog-class window titled `title`: a box under another modal one is disabled.
bool is_box_window(HWND hwnd, const std::wstring& title)
{
    wchar_t cls[16];
    if (!IsWindowVisible(hwnd) || !IsWindowEnabled(hwnd) || GetClassNameW(hwnd, cls, 16) == 0 || std::wcscmp(cls, L"#32770") != 0)
        return false;
    std::wstring text(std::size_t(GetWindowTextLengthW(hwnd)) + 1, L'\0');
    text.resize(std::size_t(std::max(0, GetWindowTextW(hwnd, text.data(), int(text.size())))));
    return text == title;
}

// The message box or task dialog wx shows for `box`: a window of this thread, in this process, with the box's
// caption. The thread's active window when it is one, else the first such window.
HWND shown_box(const wxMessageDialogBase& box)
{
    struct Search
    {
        std::wstring title;
        HWND         found = nullptr;
    } search{box.GetTitle().ToStdWstring()};
    if (HWND active = GetActiveWindow(); active != nullptr && is_box_window(active, search.title))
        return active;
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(param);
            if (!is_box_window(hwnd, s.title))
                return TRUE;
            s.found = hwnd;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.found;
}
#endif

// Presses the button `id` (one of message_box_buttons()) of the open system message box `dialog`. The press is
// queued to the box's own window, which closes once its loop runs again, after the caller returns.
bool press_message_box(wxDialog* dialog, int id)
{
    if (!has_box_button(dialog, id))
        return false;
#ifdef _WIN32
    const wxMessageDialogBase* box  = dynamic_cast<wxMessageDialog*>(dialog);
    const HWND                 hwnd = box != nullptr ? shown_box(*box) : nullptr;
    if (hwnd == nullptr)
        return false;
    int win = id == wxID_YES ? IDYES : id == wxID_NO ? IDNO : id == wxID_CANCEL ? IDCANCEL : IDOK;
    // A message box's buttons are its children, which tell it of a click by WM_COMMAND.
    if (HWND button = GetDlgItem(hwnd, win))
        return PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(win, BN_CLICKED), reinterpret_cast<LPARAM>(button)) != 0;
    // A task dialog, which wx shows where Windows has one, takes a click by message. wx gives a box with only OK a
    // Cancel button labelled OK, so that Escape closes it.
    if (id == wxID_OK && (box->GetMessageDialogStyle() & (wxYES_NO | wxCANCEL)) == 0)
        win = IDCANCEL;
    return PostMessageW(hwnd, TDM_CLICK_BUTTON, WPARAM(win), 0) != 0;
#else
    // macOS: an open alert runs none of wx's events, so no press reaches it on the UI thread; see
    // press_open_message_box(), which presses it from the caller's thread.
    return false;
#endif
}

} // namespace

#ifdef __APPLE__
std::optional<json> press_open_message_box(const json& published, const std::string& button, int wanted)
{
    if (!published.is_array() || published.empty() || !published.back().is_object())
        return std::nullopt;
    const json& top = published.back();
    if (!top.value("native", false) || top.value("class", std::string()) != "wxMessageDialog")
        return std::nullopt;
    const std::uint64_t serial = top.value("id", std::uint64_t(0));
    const std::string   title  = top.value("title", std::string());
    const json          buttons = top.value("buttons", json::array());
    if (wanted != 0 && std::uint64_t(wanted) != serial)
        return json{{"error", "That dialog is not the innermost open one"}, {"code", "not_innermost"}, {"dialogs", published}};
    const int         standard = standard_dialog_button(button);
    const std::string name     = lower_ascii(button);
    const json*       pick     = nullptr;
    for (const json& b : buttons)
        if (b.value("id", 0) == standard || (!name.empty() && lower_ascii(b.value("label", std::string())) == name))
            pick = &b;
    if (pick == nullptr)
        return json{{"error", "The dialog shows no such button"}, {"code", "no_such_button"}, {"title", title}, {"buttons", buttons}};
    // The box is on the stack from the moment it is asked for, a little before its window is up: up to 1 s.
    bool pressed = false;
    for (int tries = 0; tries < 10 && !pressed; ++tries)
        pressed = mac_agent_press_alert_button(pick->value("label", std::string()), 100);
    if (!pressed)
        return json{{"error", "The message box did not come up within 1 s, so its button could not be pressed; read app_state again"},
                    {"code", "box_not_shown"}, {"title", title}, {"buttons", buttons}};
    return json{{"queued", true}, {"dialog", serial}, {"title", title}, {"button", pick->value("id", 0)},
                {"label", pick->value("label", std::string())}, {"native", true}, {"ends_without_button", false}, {"buttons", buttons}};
}
#endif

json dialog_buttons(wxDialog* dialog)
{
    if (json box = message_box_buttons(dialog); !box.empty())
        return box;
    json out = json::array();
    for (wxWindow* button : shown_buttons(dialog))
        out.push_back({{"id", button->GetId()}, {"label", button_label(button)}, {"enabled", button->IsEnabled()}});
    return out;
}

wxWindow* find_dialog_button(wxDialog* dialog, int id)
{
    for (wxWindow* button : shown_buttons(dialog))
        if (button->GetId() == id)
            return button;
    return nullptr;
}

int resolve_dialog_button(wxDialog* dialog, const std::string& button)
{
    if (const json box = message_box_buttons(dialog); !box.empty()) {
        const int         standard = standard_dialog_button(button);
        const std::string wanted   = lower_ascii(button);
        for (const json& b : box)
            if (b["id"].get<int>() == standard || (!wanted.empty() && lower_ascii(b["label"].get<std::string>()) == wanted))
                return b["id"].get<int>();
        return wxID_NONE;
    }
    const std::vector<wxWindow*> buttons = shown_buttons(dialog);
    if (const int id = standard_dialog_button(button); id != wxID_NONE)
        for (wxWindow* b : buttons)
            if (b->GetId() == id)
                return id;
    const std::string wanted = lower_ascii(button);
    for (wxWindow* b : buttons)
        if (!wanted.empty() && lower_ascii(button_label(b)) == wanted)
            return b->GetId();
    return wxID_NONE;
}

void press_button(wxWindow* button, const ModalTracker& modals)
{
    if (dynamic_cast<::Button*>(button) == nullptr) {
        wxCommandEvent event(wxEVT_BUTTON, button->GetId());
        event.SetEventObject(button);
        button->GetEventHandler()->ProcessEvent(event);
        return;
    }
    const wxWeakRef<wxWindow> weak(button);
    const std::uint64_t       before = modals.opened();
    const wxSize              size   = button->GetSize();
    for (const wxEventType type : {wxEVT_LEFT_DOWN, wxEVT_LEFT_UP}) {
        wxMouseEvent event(type);
        event.SetEventObject(button);
        event.SetId(button->GetId());
        event.m_x        = size.x / 2;
        event.m_y        = size.y / 2;
        event.m_leftDown = type == wxEVT_LEFT_DOWN;
        button->GetEventHandler()->ProcessEvent(event);
        if (weak.get() == nullptr)
            return;
        // A dialog or menu that came up meanwhile took the release, as it does from a real mouse.
        if (modals.opened() != before) {
            if (button->HasCapture())
                button->ReleaseMouse();
            return;
        }
    }
}

DialogPress press_dialog_button(wxDialog* dialog, int id, const ModalTracker& modals)
{
    if (dialog == nullptr)
        return DialogPress::Missing;
    if (dynamic_cast<wxMessageDialog*>(dialog) != nullptr)
        return press_message_box(dialog, id) ? DialogPress::Pressed : DialogPress::Missing;
    if (wxWindow* button = find_dialog_button(dialog, id)) {
        if (!button->IsEnabled())
            return DialogPress::Disabled;
        press_button(button, modals);
        return DialogPress::Pressed;
    }
    if ((id == wxID_CANCEL || id == wxID_CLOSE) && dialog->IsModal() && !is_native_dialog(dialog)) {
        close_dialog_as_its_close_box(dialog);
        return DialogPress::Ended;
    }
    return DialogPress::Missing;
}

bool close_dialog_as_its_close_box(wxDialog* dialog)
{
    // Close(), not EndModal(): the close event goes to the dialog's own handler first, which is where a dialog
    // saves what it keeps (its size, its settings) or refuses to go. A dialog without one gets wx's own handling,
    // which ends it as Cancel does.
    return dialog != nullptr && dialog->Close(false);
}

std::string class_name(const wxWindow* window)
{
    if (window == nullptr)
        return {};
    const char* raw = typeid(*window).name();
#ifndef _MSC_VER
    int         status    = 0;
    char*       demangled = abi::__cxa_demangle(raw, nullptr, nullptr, &status);
    std::string out       = status == 0 && demangled != nullptr ? demangled : raw;
    std::free(demangled);
    return out;
#else
    std::string out = raw;
    for (const char* prefix : {"class ", "struct "})
        if (out.rfind(prefix, 0) == 0)
            out.erase(0, std::char_traits<char>::length(prefix));
    return out;
#endif
}

}}} // namespace Slic3r::GUI::Mcp
