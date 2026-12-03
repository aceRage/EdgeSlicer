#pragma once
#include "SlicingPipelinePluginCapability.hpp"
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>
#include "slic3r/plugin/PyPluginTrampoline.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginImportApi.hpp"
#include <boost/filesystem.hpp>
#include "slic3r/plugin/PythonPluginInterface.hpp"

namespace Slic3r {
class PySlicingPipelinePluginCapabilityTrampoline : public PyPluginCommonTrampoline<SlicingPipelinePluginCapability> {
public:
    using PyPluginCommonTrampoline<SlicingPipelinePluginCapability>::PyPluginCommonTrampoline;
    ExecutionResult execute(SlicingPipelineContext& ctx) override {
        // D10: an in-process slicing step may not wait on the import question.
        const plugin_import::ScopedSlicingStep slicing_step;
        ORCA_PY_OVERRIDE_AUDITED(
            [&]{
                // At Step.psGCodePostProcess the plugin edits the exported G-code file, which lives
                // outside data_dir() (a temp/output folder), so writing to it would otherwise be
                // blocked by the audit sandbox. Grant that folder as a scoped allowed root. UltraNet
                // {data_dir}/plugins stays denied regardless.
                if (!ctx.gcode_path.empty())
                    ::Slic3r::PluginAuditManager::instance().add_scoped_allowed_root(
                        boost::filesystem::path(ctx.gcode_path).parent_path());
            },
            PYBIND11_OVERRIDE_PURE,
            ExecutionResult, SlicingPipelinePluginCapability, execute, ctx);
    }
};
} // namespace Slic3r
