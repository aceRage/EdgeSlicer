#include "AgentPicker.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <wx/filedlg.h>

#include <utility>

namespace Slic3r { namespace GUI { namespace AgentPicker {

namespace {

struct Shared
{
    Purpose             purpose;
    const wxFileDialog* dialog = nullptr; // only compared, never followed
    wxArrayString       paths;
};

Shared& shared()
{
    static Shared s;
    return s;
}

} // namespace

Scope::Scope(Purpose::Kind kind, std::string what) : m_before(std::move(shared().purpose)) { shared().purpose = Purpose{kind, std::move(what)}; }

Scope::~Scope() { shared().purpose = std::move(m_before); }

const Purpose& purpose() { return shared().purpose; }

void picked_paths(const wxFileDialog& dialog, wxArrayString& paths)
{
    if (AgentTestMode::enabled() && shared().dialog == &dialog)
        paths = shared().paths;
    else
        dialog.GetPaths(paths);
}

void set_picked_paths(const wxFileDialog& dialog, const wxArrayString& paths)
{
    if (!AgentTestMode::enabled())
        return;
    shared().dialog = &dialog;
    shared().paths  = paths;
}

void forget_picked_paths()
{
    shared().dialog = nullptr;
    shared().paths.Clear();
}

}}} // namespace Slic3r::GUI::AgentPicker
