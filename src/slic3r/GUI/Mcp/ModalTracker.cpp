#include "libslic3r/AsciiCtype.hpp"
#include "ModalTracker.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <wx/anybutton.h>
#include <wx/colordlg.h>
#include <wx/dialog.h>
#include <wx/dirdlg.h>
#include <wx/event.h>
#include <wx/filedlg.h>
#include <wx/fontdlg.h>
#include <wx/msgdlg.h>
#include <wx/string.h>
#include <wx/utils.h>
#include <wx/window.h>

#include <boost/log/trivial.hpp>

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

ModalTracker::ModalTracker() { Register(); }

ModalTracker::~ModalTracker() { Unregister(); }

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
        out.push_back(entry.dialog);
    return out;
}

json ModalTracker::snapshot() const
{
    json out = json::array();
    for (const Entry& entry : m_stack) {
        const wxClassInfo* info = entry.dialog->GetClassInfo();
        out.push_back({{"id", entry.serial},
                       {"title", std::string(entry.dialog->GetTitle().ToUTF8().data())},
                       {"class", info != nullptr ? std::string(wxString(info->GetClassName()).ToUTF8().data()) : std::string()},
                       {"shown", entry.dialog->IsShown()},
                       {"native", is_native_dialog(entry.dialog)},
                       {"buttons", dialog_buttons(entry.dialog)}});
    }
    return out;
}

int ModalTracker::Enter(wxDialog* dialog)
{
    // A file or folder picker never opens in a test copy: it is cancelled, as a person's Cancel would, and the
    // refusal is counted and logged like every other cut of agent test mode. The check is of the dialog's class,
    // so it holds for every picker, whatever opened it.
    if (is_picker(dialog)) {
        ++m_pickers_refused;
        Slic3r::AgentTestMode::refuse("opening a file or folder picker");
        BOOST_LOG_TRIVIAL(warning) << "MCP: a picker was cancelled as it opened: " << dialog->GetTitle().ToUTF8().data();
        return wxID_CANCEL;
    }
    m_stack.push_back({dialog, m_next++});
    return wxID_NONE;
}

void ModalTracker::Exit(wxDialog* dialog)
{
    // Dialogs close innermost first, but one closed out of turn must not leave the stack wrong.
    const auto it = std::find_if(m_stack.rbegin(), m_stack.rend(), [dialog](const Entry& entry) { return entry.dialog == dialog; });
    if (it != m_stack.rend())
        m_stack.erase(std::next(it).base());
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

json dialog_buttons(wxDialog* dialog)
{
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

DialogPress press_dialog_button(wxDialog* dialog, int id)
{
    if (dialog == nullptr)
        return DialogPress::Missing;
    if (wxWindow* button = find_dialog_button(dialog, id)) {
        if (!button->IsEnabled())
            return DialogPress::Disabled;
        // The click as the button itself sends it (wxButton, and Widgets/Button::sendButtonEvent()).
        wxCommandEvent event(wxEVT_BUTTON, id);
        event.SetEventObject(button);
        button->GetEventHandler()->ProcessEvent(event);
        return DialogPress::Pressed;
    }
    if ((id == wxID_CANCEL || id == wxID_CLOSE) && dialog->IsModal() && !is_native_dialog(dialog)) {
        dialog->EndModal(wxID_CANCEL);
        return DialogPress::Ended;
    }
    return DialogPress::Missing;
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
