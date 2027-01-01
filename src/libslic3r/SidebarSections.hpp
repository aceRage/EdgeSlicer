#ifndef slic3r_SidebarSections_hpp_
#define slic3r_SidebarSections_hpp_

// The sections of the Prepare sidebar that move as a whole (tests/design_separate_sidebar_sections.md).

#include <array>
#include <cstddef>

namespace Slic3r {
namespace SidebarSections {

// In the order the sidebar shows them.
enum class Section { Printer, Filaments, Process };
constexpr size_t                     COUNT = 3;
constexpr std::array<Section, COUNT> ALL{Section::Printer, Section::Filaments, Section::Process};

// For window names, the saved layout and the log; not shown to the user.
constexpr const char *name(Section section)
{
    return section == Section::Printer ? "printer" : section == Section::Filaments ? "filaments" : "process";
}

} // namespace SidebarSections
} // namespace Slic3r

#endif // slic3r_SidebarSections_hpp_
