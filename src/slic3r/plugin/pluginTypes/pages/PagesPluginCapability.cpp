#include "PagesPluginCapability.hpp"
#include "PagesPluginCapabilityTrampoline.hpp"

#include "../../OrcaApiVersion.hpp"
#include "../../PluginJsonPy.hpp"

#include <boost/log/trivial.hpp>

#include <atomic>
#include <memory>
#include <string>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace Slic3r {

void PagesPluginCapability::RegisterBindings(pybind11::module_& module)
{
    BOOST_LOG_TRIVIAL(debug) << "Registering orca.pages compatibility bindings";

    auto pages = module.def_submodule("pages", "Plugin page API (compatibility stub: EdgeSlicer does not show plugin tabs yet)");

    // Names, signatures and defaults follow Orca 2.5's orca.pages.PagesPluginCapabilityBase.
    py::class_<PagesPluginCapability, PluginCapabilityInterface, PyPagesPluginCapabilityTrampoline,
               std::shared_ptr<PagesPluginCapability>>(
        pages, "PagesPluginCapabilityBase",
        "Base for a page capability. In OrcaSlicer a page is a main-window tab, labelled with get_name(),\n"
        "showing the HTML get_ui() returns. EdgeSlicer accepts and lists page capabilities but does not\n"
        "show plugin tabs yet (\"pages are not supported yet\"); the plugin's other capabilities still work.")
        .def(py::init<>())
        .def("get_type", &PagesPluginCapability::get_type, "Return PluginType.Pages.")
        .def("get_ui", &PagesPluginCapability::get_ui,
             "Required. Return the page as an HTML document string. Not called by EdgeSlicer yet.")
        .def("get_icon", &PagesPluginCapability::get_icon,
             "Return the tab icon: a path to an .svg or .png file, or a bundled image name. The default returns \"\".")
        .def("on_message", &PagesPluginCapability::on_message, py::arg("data"),
             "Called when the page calls window.orca.postMessage(data). Never called by EdgeSlicer yet.")
        .def(
            "post_message",
            [](PagesPluginCapability& capability, py::object data) { capability.post_message(py_to_json(data).dump()); },
            py::arg("data"), "Send a JSON-compatible value to the page. No page is shown in EdgeSlicer yet, so it is dropped.");

    // Anything else under orca.pages (a name a later Orca adds) keeps Edge's clear message instead
    // of a bare AttributeError. PagesPluginCapabilityBase is a real attribute, so it never gets here.
    pages.def("__getattr__", [](const std::string& attr) -> py::object { throw edge_plugin_api_unavailable("orca.pages." + attr); });
}

void PagesPluginCapability::post_message(const std::string& message)
{
    // Log the first drop of the session only: a page plugin may post on every lifecycle event.
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        BOOST_LOG_TRIVIAL(info) << "Plugin page '" << name() << "' posted a message (" << message.size()
                                << " bytes); " << k_pages_not_supported_message << ", so it was dropped";
}

} // namespace Slic3r
