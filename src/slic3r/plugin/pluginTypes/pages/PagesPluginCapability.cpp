#include "PagesPluginCapability.hpp"
#include "PagesPluginCapabilityTrampoline.hpp"

#include "../../OrcaApiVersion.hpp"
#include "../../PluginJsonPy.hpp"
#include "../../ipc/PluginIpcProtocol.hpp"

#include <boost/log/trivial.hpp>

#include <nlohmann/json.hpp>

#include <atomic>
#include <exception>
#include <memory>
#include <string>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>

namespace py = pybind11;

namespace Slic3r {

void PagesPluginCapability::RegisterBindings(pybind11::module_& module)
{
    BOOST_LOG_TRIVIAL(debug) << "Registering orca.pages bindings";

    auto pages = module.def_submodule("pages", "Plugin page API: a main-window tab showing the plugin's HTML");

    // Names, signatures and defaults follow Orca 2.5's orca.pages.PagesPluginCapabilityBase.
    py::class_<PagesPluginCapability, PluginCapabilityInterface, PyPagesPluginCapabilityTrampoline,
               std::shared_ptr<PagesPluginCapability>>(
        pages, "PagesPluginCapabilityBase",
        "Base for a page capability: a tab in the main window, labelled with get_name(), that shows the HTML\n"
        "get_ui() returns. The page sends data to the plugin with window.orca.postMessage(data), which calls\n"
        "on_message(), and receives what post_message() sends through window.orca.onMessage(callback).\n"
        "EdgeSlicer shows the tab for plugins in the sandboxed plugin helper; the page follows the rules of\n"
        "plugin windows (no remote scripts, styles or frames, images only from the plugin's allowed hosts).")
        .def(py::init<>())
        .def("get_type", &PagesPluginCapability::get_type, "Return PluginType.Pages.")
        .def("get_ui", &PagesPluginCapability::get_ui,
             "Required. Return the page as an HTML document string. EdgeSlicer calls it when it loads the plugin.")
        .def("get_icon", &PagesPluginCapability::get_icon,
             "Return the tab icon: a path to an .svg or .png file, or a bundled image name. The default returns \"\".\n"
             "EdgeSlicer shows its own plugin tab icon.")
        .def("on_message", &PagesPluginCapability::on_message, py::arg("data"),
             "Called when the page calls window.orca.postMessage(data). Receives data decoded from JSON: a dict, list,\n"
             "str, number, bool or None. The return value is ignored; answer with post_message(). The default does nothing.")
        .def(
            "post_message",
            [](PagesPluginCapability& capability, py::object data) { capability.post_message(py_to_json(data).dump()); },
            py::arg("data"), "Send a JSON-compatible value to the page's window.orca.onMessage handlers.");

    // Anything else under orca.pages (a name a later Orca adds) keeps Edge's clear message instead
    // of a bare AttributeError. PagesPluginCapabilityBase is a real attribute, so it never gets here.
    pages.def("__getattr__", [](const std::string& attr) -> py::object { throw edge_plugin_api_unavailable("orca.pages." + attr); });
}

void PagesPluginCapability::post_message(const std::string& message)
{
    if (plugin_ipc::in_child_process()) {
        // The tab lives in EdgeSlicer: one host call per post. Fire-and-forget as in Orca: a page
        // that is not open (never shown yet, or closed) drops it there, and a refusal is logged
        // here, never raised into the plugin.
        try {
            nlohmann::json data = nlohmann::json::parse(message, nullptr, false);
            if (data.is_discarded())
                data = message;
            plugin_ipc::call_host("host.ui.page_post", {{"page", name()}, {"data", std::move(data)}});
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin page '" << name() << "': post_message not delivered: " << ex.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin page '" << name() << "': post_message not delivered";
        }
        return;
    }
    // Log the first drop of the session only: a page plugin may post on every lifecycle event.
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true))
        BOOST_LOG_TRIVIAL(info) << "Plugin page '" << name() << "' posted a message (" << message.size()
                                << " bytes); " << k_pages_not_supported_message << ", so it was dropped";
}

} // namespace Slic3r
