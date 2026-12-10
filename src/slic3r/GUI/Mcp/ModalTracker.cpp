#include "ModalTracker.hpp"

#include <wx/dialog.h>
#include <wx/string.h>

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

json ModalTracker::snapshot() const
{
    json out = json::array();
    for (const Entry& entry : m_stack) {
        const wxClassInfo* info = entry.dialog->GetClassInfo();
        out.push_back({{"id", entry.serial},
                       {"title", std::string(entry.dialog->GetTitle().ToUTF8().data())},
                       {"class", info != nullptr ? std::string(wxString(info->GetClassName()).ToUTF8().data()) : std::string()},
                       {"shown", entry.dialog->IsShown()}});
    }
    return out;
}

int ModalTracker::Enter(wxDialog* dialog)
{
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

}}} // namespace Slic3r::GUI::Mcp
