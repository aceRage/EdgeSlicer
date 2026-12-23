#include "PersonOnly.hpp"

#include <unordered_map>
#include <utility>

#include <wx/window.h>

namespace Slic3r {
namespace GUI {

namespace {

struct PersonOnlyMark
{
    std::string           why;
    std::function<bool()> applies;
};

std::unordered_map<const wxWindow*, PersonOnlyMark>& person_only_marks()
{
    static std::unordered_map<const wxWindow*, PersonOnlyMark> marks;
    return marks;
}

} // namespace

void mark_person_only(wxWindow* window, const std::string& why, std::function<bool()> applies)
{
    if (window == nullptr || why.empty())
        return;
    const bool known = person_only_marks().count(window) != 0;
    person_only_marks()[window] = PersonOnlyMark{why, std::move(applies)};
    if (!known)
        window->Bind(wxEVT_DESTROY, [window](wxWindowDestroyEvent& evt) {
            evt.Skip();
            if (evt.GetEventObject() == window) // not a child's
                person_only_marks().erase(window);
        });
}

std::string person_only_reason(const wxWindow* window)
{
    const auto it = person_only_marks().find(window);
    if (it == person_only_marks().end() || (it->second.applies && !it->second.applies()))
        return {};
    return it->second.why;
}

} // namespace GUI
} // namespace Slic3r
