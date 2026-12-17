#pragma once

#include <nlohmann/json.hpp>

#include <wx/modalhook.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class wxDialog;
class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

// The modal dialogs that are open, outermost first. UI thread only.
//
// Edge: the stack, under the names of OrcaSlicer's ModalTracker (#17819), plus what dialog_answer needs of upstream's
// file: a dialog's buttons and a press of one. Not ported: auto-answer rules, presses of a system-drawn message
// box, a picker answered with a path. app_state lists the dialogs and the guards refuse a Mutate call behind one.
//
// The one dialog it answers is a file or folder picker, which never opens in a test copy: Enter() returns
// wxID_CANCEL for it, as if the person had cancelled, and it is not put on the stack. The rule is default-deny: no
// command hands a path to a dialog, so no dialog command can write to a place the caller did not name. Every other
// dialog gets wxID_NONE and opens. wx calls the hook registered last first and stops at the first hook that
// answers, and a dialog a hook answers gets no Exit() on any hook (wx/modalhook.h). So a hook called after this one
// must not answer either, or the stack would keep a dialog that never opened. In agent test mode, the only mode
// this tracker runs in, RemoteAccess's dialog policy answers nothing (tests/design_orca_mcp_port.md, section 11.3).
class ModalTracker : public wxModalDialogHook
{
public:
    ModalTracker();
    ~ModalTracker() override;
    ModalTracker(const ModalTracker&)            = delete;
    ModalTracker& operator=(const ModalTracker&) = delete;

    // The topmost dialog, or nullptr.
    wxDialog* top() const { return m_stack.empty() ? nullptr : m_stack.back().dialog; }
    // The open modal dialogs, outermost first.
    std::vector<wxDialog*> stack() const;
    // A number that names `dialog` for as long as it is open, never reused; 0 when it is not open.
    std::uint64_t serial(const wxDialog* dialog) const;
    bool          any_open() const { return !m_stack.empty(); }
    // [{id, title, class, shown, native, buttons}], outermost first.
    nlohmann::json snapshot() const;
    // The last snapshot() taken as a dialog opened or closed, or as the guards read the stack. Any thread: it is what
    // there is to report while a dialog the system draws holds the UI thread and no call can run there.
    nlohmann::json published() const;
    // Takes snapshot() for published(). UI thread only.
    void publish();
    // How many dialogs opened since the tracker was made.
    std::uint64_t opened() const { return m_next - 1; }
    // How many file and folder pickers were cancelled as they opened.
    std::uint64_t pickers_refused() const { return m_pickers_refused; }

protected:
    int  Enter(wxDialog* dialog) override;
    void Exit(wxDialog* dialog) override;

private:
    struct Entry
    {
        wxDialog*     dialog;
        std::uint64_t serial;
    };
    std::vector<Entry> m_stack;
    std::uint64_t      m_next = 1;
    std::uint64_t      m_pickers_refused = 0;
    mutable std::mutex m_published_mutex;
    nlohmann::json     m_published = nlohmann::json::array();
};

// True for dialogs the system draws (wxMessageDialog, file, folder, colour and font pickers): they have no wx
// windows inside to read or press.
bool is_native_dialog(wxDialog* dialog);
// True for file and folder pickers, which a test copy never opens (ModalTracker).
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
DialogPress press_dialog_button(wxDialog* dialog, int id);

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
