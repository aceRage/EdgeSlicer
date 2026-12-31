#pragma once

#include <nlohmann/json.hpp>

#include "McpPickerRules.hpp"
#include "slic3r/GUI/AgentMenu.hpp"
#include "slic3r/GUI/AgentPicker.hpp"

#include <wx/modalhook.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class wxDialog;
class wxEventLoopBase;
class wxMenu;
class wxMenuItem;

namespace Slic3r { namespace GUI { namespace Mcp {

// The modal dialogs that are open, outermost first. UI thread only.
//
// Edge: the stack, under the names of OrcaSlicer's ModalTracker (#17819), plus what dialog_answer needs of upstream's
// file: a dialog's buttons and a press of one. Not ported: auto-answer rules, presses of a system-drawn message
// box. app_state lists the dialogs and the guards refuse a Mutate call behind one.
//
// Two things the system draws are never drawn in a test copy: a file or folder picker, and a popup menu
// (AgentMenu.hpp). Each runs a loop of its own that no command could answer. The tracker holds them instead: it puts
// them on the same stack as the dialogs, so whatever is innermost is what must be answered first, and runs an event
// loop of ours on the opener's stack until a command answers (dialog_answer {path}, menu_choose) or the app stops
// (release_holds()). The opener then goes on as after a person's pick or cancel. A picker takes only what the path
// rules let through (McpPickerRules.hpp); the tracker is handed the checked path.
//
// Every other dialog gets wxID_NONE and opens. wx calls the hook registered last first and stops at the first hook
// that answers, and a dialog a hook answers gets no Exit() on any hook (wx/modalhook.h): a held picker takes itself off
// the stack. So a hook called after this one must not answer either, or the stack would keep a dialog that never
// opened. In agent test mode, the only mode this tracker runs in, RemoteAccess's dialog policy answers nothing
// (tests/design_orca_mcp_port.md, section 11.3).

// What a held picker asks for, as plain data any thread may keep.
struct PickerInfo
{
    enum class Mode { Open, Save, Folder };
    std::uint64_t             serial = 0;
    Mode                      mode   = Mode::Open;
    bool                      multiple = false;
    std::string               title, message, directory, file_name;
    std::vector<PickerFilter> filters;
    AgentPicker::Purpose      purpose;
};
// Why no command may answer this picker with a path (refused_key, refused_file), or nothing. It can always be cancelled.
FileRefusal purpose_refusal(const AgentPicker::Purpose& purpose);

class ModalTracker : public wxModalDialogHook, public AgentMenu::Host
{
public:
    ModalTracker();
    ~ModalTracker() override;
    ModalTracker(const ModalTracker&)            = delete;
    ModalTracker& operator=(const ModalTracker&) = delete;

    // The topmost dialog, or nullptr. A menu may be open over it: see held().
    wxDialog* top() const;
    // The open modal dialogs, held pickers with them, outermost first.
    std::vector<wxDialog*> stack() const;
    // A number that names `dialog` for as long as it is open, never reused; 0 when it is not open.
    std::uint64_t serial(const wxDialog* dialog) const;
    // Whether anything waits for an answer: a dialog, a picker or a menu.
    bool          any_open() const { return !m_stack.empty(); }
    // The serial of whatever is innermost, 0 for nothing.
    std::uint64_t top_serial() const { return m_stack.empty() ? 0 : m_stack.back().serial; }
    // Whether the innermost of them is a dialog with elements of its own to click or set.
    bool          in_dialog() const { return !m_stack.empty() && m_stack.back().hold == nullptr; }
    // Whether the innermost of them is a held menu or picker, which takes no click and no value.
    bool          held() const { return !m_stack.empty() && m_stack.back().hold != nullptr; }
    // Throws ToolFailure (menu_open or picker_open, with the way to answer it) while held().
    void          require_not_held() const;
    // Whether a dialog that is no held picker is open anywhere on the stack.
    bool          any_real_dialog() const;

    // The held picker, when it is innermost and not answered yet.
    std::optional<PickerInfo> picker() const;
    // Answers it: `paths` as the picker gives them to its opener (checked by the caller), `filter` the row of its type
    // list. No paths: cancelled. False when `serial` is not the innermost open picker any more.
    bool                      answer_picker(std::uint64_t serial, std::vector<std::string> paths, int filter);
    // The held menu, when it is innermost and not answered yet, and the window it opened from (nullptr once gone).
    wxMenu*                   menu() const;
    wxWindow*                 menu_window() const;
    // Answers it: the entry's path (pick_menu_entry()), or "" to dismiss it.
    bool                      answer_menu(std::uint64_t serial, std::string path);
    // Dismisses every held menu and cancels every held picker. Their loops end once control is back in them, innermost
    // first. `for_good`: nothing is held any more, as the app is going. Returns how many there were.
    std::size_t               release_holds(bool for_good = false);
    std::size_t               holds() const;

    // AgentMenu::Host
    wxMenuItem* hold_menu(wxWindow& window, wxMenu& menu) override;

    // [{id, title, class, shown, native, buttons}], outermost first. A held picker also has `picker` (mode, file types,
    // the name and folder it starts with), a held menu `menu: true` and `opened_by`.
    nlohmann::json snapshot() const;
    // The last snapshot() taken as a dialog opened or closed, or as the guards read the stack. Any thread: it is what
    // there is to report while a dialog the system draws holds the UI thread and no call can run there.
    nlohmann::json published() const;
    // Takes snapshot() for published(). UI thread only.
    void publish();
    // How many dialogs opened since the tracker was made.
    std::uint64_t opened() const { return m_next - 1; }

protected:
    int  Enter(wxDialog* dialog) override;
    void Exit(wxDialog* dialog) override;

private:
    // A picker or menu that is held; lives on the stack of run_hold()'s caller.
    struct Hold
    {
        PickerInfo               picker;
        wxMenu*                  menu = nullptr;
        wxWeakRef<wxWindow>      window; // the menu's
        wxEventLoopBase*         loop     = nullptr;
        bool                     answered = false;
        std::vector<std::string> paths; // a picker's answer; empty: cancelled
        int                      filter = -1;
        std::string              entry; // a menu's answer; empty: dismissed
    };
    struct Entry
    {
        wxDialog*     dialog; // nullptr for a menu
        std::uint64_t serial;
        Hold*         hold = nullptr;
    };
    int  hold_picker(wxDialog& dialog);
    // Runs the loop until the hold is answered. False when the tracker went meanwhile: touch nothing of it then.
    bool run_hold(Hold& hold, wxDialog* dialog);
    static void answer(Hold& hold);
    std::vector<Entry> m_stack;
    std::uint64_t      m_next = 1;
    bool               m_no_more_holds = false;
    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    mutable std::mutex m_published_mutex;
    nlohmann::json     m_published = nlohmann::json::array();
};

// True for dialogs the system draws (wxMessageDialog, file, folder, colour and font pickers): they have no wx
// windows inside to read or press.
bool is_native_dialog(wxDialog* dialog);
// True for file and folder pickers, which a test copy holds instead of drawing (ModalTracker).
bool is_picker(wxDialog* dialog);
// The standard id a button name stands for (yes, no, ok, cancel, close, apply, save) or a numeric id, or wxID_NONE.
int standard_dialog_button(const std::string& button);
// The buttons of a message box the system draws (wxMessageBox, wxMessageDialog), from its style: [{id, label,
// enabled}] with the ids wxID_YES, wxID_NO, wxID_OK, wxID_CANCEL. Empty for any other dialog, and on Linux (not
// ported). On macOS an open alert runs none of wx's events: press_open_message_box() presses it.
nlohmann::json message_box_buttons(wxDialog* dialog);
// The shown buttons of a wx dialog, or those of a system message box: [{id, label, enabled}]. Empty for any other
// dialog the system draws. UI thread only.
nlohmann::json dialog_buttons(wxDialog* dialog);
// The id a button name, label (mnemonic and case aside) or numeric id stands for among the dialog's shown
// buttons, or wxID_NONE. UI thread only.
int resolve_dialog_button(wxDialog* dialog, const std::string& button);
// The shown button with `id` in `dialog`, or nullptr. UI thread only.
wxWindow* find_dialog_button(wxDialog* dialog, int id);

// Presses a button as a person does, by handing it the events of the press, in this process: a wxButton its click
// event; our own Widgets/Button the mouse button going down and up in its middle, from which it makes the click event
// itself. Some of ours act on the mouse going down and never see a click event. UI thread only.
void press_button(wxWindow* button, const ModalTracker& modals);

// What press_dialog_button() did.
enum class DialogPress
{
    Pressed,  // the button's own handler ran
    Ended,    // no shown button has the id, and the dialog was asked to close, as its close box asks it
    Disabled, // the button is shown but disabled: nothing happened
    Missing,  // no shown button has the id: nothing happened
};
// A system message box is pressed by a message queued to its own window, which is this process's: that is how its
// own buttons tell it of a click. Nothing is sent to the desktop.
// Presses the button with `id` in `dialog` by handing its click event to its own handler, in this process: no
// pointer moves and no key is sent. Without such a button, cancel and close ask a modal dialog to close as its
// close box does. A disabled button is not pressed: the dialog disabled it on purpose. UI thread only.
DialogPress press_dialog_button(wxDialog* dialog, int id, const ModalTracker& modals);

#ifdef __APPLE__
// macOS: an open system message box (NSAlert) runs none of wx's events, so no UI call can press it. This presses
// the button `button` (a name or label, as dialog_answer takes it) of the box on top of `published`
// (ModalTracker::published()) from the calling thread: the box's own button is clicked in this process
// (Mcp/MacAgentApp.mm), no pointer moves and no key is sent. nullopt when the innermost dialog is no system message
// box; otherwise dialog_answer's reply, or {error, code} when nothing was pressed. Any thread.
std::optional<nlohmann::json> press_open_message_box(const nlohmann::json& published, const std::string& button, int wanted);
#endif

// Asks `dialog` to close the way its close box does: the close event goes to the dialog's own close handler, which
// may refuse; a dialog without one is ended as Cancel ends it. False when the dialog refused. UI thread only.
bool close_dialog_as_its_close_box(wxDialog* dialog);

// A window's C++ class as the compiler names it, without "class " / "struct "; "" for none.
std::string class_name(const wxWindow* window);

}}} // namespace Slic3r::GUI::Mcp
