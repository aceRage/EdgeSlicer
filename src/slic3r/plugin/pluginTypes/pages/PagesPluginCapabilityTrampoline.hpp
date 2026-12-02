#pragma once

#include "PagesPluginCapability.hpp"
#include "../../PyPluginTrampoline.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>

#include <string>

namespace Slic3r {

// The overrides exist so a Python page class binds exactly as in Orca 2.5. EdgeSlicer shows no
// plugin tab yet, so none of them is called today.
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

    void on_message(std::string message) override
    {
        ORCA_PY_OVERRIDE_AUDITED([] {}, PYBIND11_OVERRIDE, void, PagesPluginCapability, on_message, message);
    }
};

} // namespace Slic3r
