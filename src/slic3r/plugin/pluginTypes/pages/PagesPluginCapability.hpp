#ifndef slic3r_PagesPluginCapability_hpp_
#define slic3r_PagesPluginCapability_hpp_

#include "../../PythonPluginInterface.hpp"

#include <string>

namespace pybind11 { class module_; }

namespace Slic3r {

// Compatibility stub for Orca 2.5's orca.pages (owner, 2026-12-01). Orca shows a page capability as
// a main-window tab with the HTML get_ui() returns. EdgeSlicer does not show plugin tabs yet, but
// the class has to exist so a plugin that subclasses orca.pages.PagesPluginCapabilityBase still
// imports and its other capabilities (scripts, pipeline steps, post-process) still register. The
// page capability itself is accepted, listed and logged as "pages are not supported yet"; nothing
// calls get_ui() or on_message().
class PagesPluginCapability : public PluginCapabilityInterface
{
public:
    static void RegisterBindings(pybind11::module_& module);

    PluginCapabilityType get_type() const override { return PluginCapabilityType::Pages; }

    // Same virtuals as Orca 2.5 (names, signatures, defaults), so Python overrides bind.
    virtual std::string get_ui() = 0;
    virtual void        on_message(std::string message) { (void) message; }
    virtual std::string get_icon() { return {}; }

    // Orca forwards this to the open tab. No tab exists here, so the message is dropped (logged once).
    void post_message(const std::string& message);
};

// Shown in the log (and on the capability) for every page capability that registers.
inline constexpr const char* k_pages_not_supported_message = "pages are not supported yet";

} // namespace Slic3r

#endif
