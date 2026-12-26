#pragma once

// File and folder pickers in agent test mode (Mcp/ModalTracker holds them; dialog_answer answers them with a path).
// Outside agent test mode nothing here changes what a picker does.

#include <wx/arrstr.h>

#include <string>
#include <vector>

class wxFileDialog;

namespace Slic3r { namespace GUI { namespace AgentPicker {

// What the file picked in the pickers of a scope is for, where a command may not name just any file:
struct Purpose
{
    enum class Kind {
        Any,
        Setting, // it becomes the value of the setting `what`; one settings_set refuses is refused here too
        Program, // it is unpacked over the app's own files or loaded as code (`what` says which): never picked by a command
        Presets, // presets to import: only a .json whose keys settings_set would all write
    };
    Kind        kind = Kind::Any;
    std::string what;
};

// Declare one before the picker is shown.
class Scope
{
public:
    explicit Scope(Purpose::Kind kind, std::string what = {});
    ~Scope();
    Scope(const Scope&)            = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Purpose m_before;
};

const Purpose& purpose();

// The files picked in a wxFD_MULTIPLE picker that ShowModal() answered wxID_OK for: as dialog.GetPaths(paths). wx keeps
// that list where only the system's own dialog can fill it, so a command's answer is kept here for the dialog it is of.
void picked_paths(const wxFileDialog& dialog, wxArrayString& paths);
void set_picked_paths(const wxFileDialog& dialog, const wxArrayString& paths);
void forget_picked_paths();

}}} // namespace Slic3r::GUI::AgentPicker
