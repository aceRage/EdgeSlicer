#pragma once

#include "PagesPluginCapability.hpp"
#include "../../PluginJsonPy.hpp"
#include "../../PyPluginTrampoline.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>

namespace Slic3r {

// The overrides exist so a Python page class binds exactly as in Orca 2.5. In the sandboxed helper
// get_ui() runs when the plugin is imported (EdgeSlicer shows the page tab from that copy) and
// on_message() for every window.orca.postMessage of the page tab.
class PyPagesPluginCapabilityTrampoline : public PyPluginCommonTrampoline<PagesPluginCapability>
{
public:
    using PyPluginCommonTrampoline<PagesPluginCapability>::PyPluginCommonTrampoline;

    std::string get_icon() override
    {
        ORCA_PY_OVERRIDE_AUDITED([] {}, PYBIND11_OVERRIDE, std::string, PagesPluginCapability, get_icon);
    }

    std::string get_ui() override
    {
        ORCA_PY_OVERRIDE_AUDITED([] {}, PYBIND11_OVERRIDE_PURE, std::string, PagesPluginCapability, get_ui);
    }

    // As in Orca 2.5: the page's value arrives as JSON text and the plugin's on_message gets it
    // decoded (a dict, list, str, number, bool or None); text that is not JSON arrives as a str.
    void on_message(std::string message) override
    {
        PluginCapabilityInterface::RefCounter ref_counter(*this);
        PythonGILState                        gil;
        if (!gil)
            throw std::runtime_error("Python interpreter is shutting down");

        ORCA_PY_AUDIT_SCOPE();

        pybind11::function override = pybind11::get_override(static_cast<const PagesPluginCapability*>(this), "on_message");
        if (!override)
            return;

        nlohmann::json data = nlohmann::json::parse(message, nullptr, false);
        if (data.is_discarded())
            data = message;

        ORCA_PY_LOGGED_OVERRIDE_BODY(override(::Slic3r::json_to_py(data)));
    }
};

} // namespace Slic3r
