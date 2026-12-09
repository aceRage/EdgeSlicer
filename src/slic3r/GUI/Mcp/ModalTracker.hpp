#pragma once

#include <nlohmann/json.hpp>

#include <wx/modalhook.h>

#include <cstdint>
#include <string>
#include <vector>

class wxDialog;
class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

// The modal dialogs that are open, outermost first. UI thread only.
//
// Edge, phase 2 of the MCP port: this is the stack alone, under the names of OrcaSlicer's ModalTracker
// (#17819), so that phase 3 can put upstream's file in its place: no auto-answer rules, no native dialogs, no
// reading of a dialog's controls, no button presses. app_state lists the dialogs and the guards refuse a Mutate
// call behind one.
//
// It never answers a dialog: Enter() always returns wxID_NONE. wx calls the hook registered last first and stops
// at the first hook that answers, and a dialog a hook answers gets no Exit() on any hook (wx/modalhook.h). So a
// hook called after this one must not answer either, or the stack would keep a dialog that never opened. In agent
// test mode, the only mode this tracker runs in, RemoteAccess's dialog policy answers nothing
// (tests/design_orca_mcp_port.md, section 11.3).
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
    // [{id, title, class, shown}], outermost first.
    nlohmann::json snapshot() const;
    // How many dialogs opened since the tracker was made.
    std::uint64_t opened() const { return m_next - 1; }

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
};

// A window's C++ class as the compiler names it, without "class " / "struct "; "" for none.
std::string class_name(const wxWindow* window);

}}} // namespace Slic3r::GUI::Mcp
