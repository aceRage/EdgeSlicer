#ifndef slic3r_PagesPluginCapability_hpp_
#define slic3r_PagesPluginCapability_hpp_

#include "../../PythonPluginInterface.hpp"

#include <string>

namespace pybind11 { class module_; }

namespace Slic3r {

// Orca 2.5's orca.pages: a page capability is a main-window tab showing the HTML get_ui() returns.
//
// Hosted plugins (the sandboxed helper, every plugin today) get the tab (owner, 2026-12-03): the
// helper calls get_ui() when it imports the plugin, EdgeSlicer shows that HTML in a tab after the
// built-in ones under the hosted-page rules of plugin windows (PluginHostUi), the page's
// window.orca.postMessage reaches on_message() in the helper, and post_message() goes back to the
// tab as a host call (host.ui.page_post). See host/PluginPages.hpp.
//
// A plugin imported in EdgeSlicer itself (the shipped-publisher-key mode with early slicing steps
// on) keeps the 2026-12-01 compatibility stub: its page is accepted and listed, no tab is shown.
class PagesPluginCapability : public PluginCapabilityInterface
{
public:
    static void RegisterBindings(pybind11::module_& module);

    PluginCapabilityType get_type() const override { return PluginCapabilityType::Pages; }

    // Same virtuals as Orca 2.5 (names, signatures, defaults), so Python overrides bind.
    virtual std::string get_ui() = 0;
    virtual void        on_message(std::string message) { (void) message; }
    virtual std::string get_icon() { return {}; }

    // `message` is JSON text. In the helper it goes to the page tab in EdgeSlicer; elsewhere no tab
    // exists and it is dropped (logged once). Never throws.
    void post_message(const std::string& message);
};

// Logged for a page capability of a plugin imported in EdgeSlicer itself (no tab there).
inline constexpr const char* k_pages_not_supported_message = "pages are shown only for plugins in the sandboxed helper";

} // namespace Slic3r

#endif
