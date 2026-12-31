// G-code export into the MCP out folder.
// Edge (mcp gaps PR-06 / Prusa Y6 adapted): export_gcode takes a name, writes only
// <datadir>/mcp/out/<name>, never sends or prints. Plain .gcode copies the plate's
// sliced working file (same bytes as plate_list's gcode_file). .gcode.3mf uses the
// same export_3mf path as File > Export plate sliced file.

#include "slic3r/GUI/Mcp/McpFileRules.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

void refuse_file(const FileRefusal& refusal)
{
    if (refusal)
        fail(refusal.code, refusal.message);
}

void refuse_while_busy(Plater& plater)
{
    if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
        fail("slicing", "A slice or job is running: wait for it (app_wait) first");
}

fs::path mcp_out_dir() { return path_from_utf8(Slic3r::data_dir()) / "mcp" / "out"; }

// McpPaths' is_own_mcp_folder, tested in automation_tests (junctions and links included).
bool is_own_mcp_out(const fs::path& dir) { return is_own_mcp_folder(dir, path_from_utf8(Slic3r::data_dir()), "out"); }

bool ends_with_ci(const std::string& s, const char* tail)
{
    const size_t n = std::char_traits<char>::length(tail);
    if (s.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char a = static_cast<unsigned char>(s[s.size() - n + i]);
        const unsigned char b = static_cast<unsigned char>(tail[i]);
        if (a == b)
            continue;
        if ((a >= 'A' && a <= 'Z' ? a + 32 : a) != (b >= 'A' && b <= 'Z' ? b + 32 : b))
            return false;
    }
    return true;
}

PartPlate* plate_for_export(Plater& plater, const json& args)
{
    PartPlateList& plates = plater.get_partplate_list();
    int            index  = plates.get_curr_plate_index();
    if (args.contains("plate")) {
        index = arg_int(args, "plate", index);
        if (index < 0 || index >= plates.get_plate_count())
            fail("no_such_plate", "Plate index " + std::to_string(index) + " is out of range");
    }
    PartPlate* plate = plates.get_plate(index);
    if (plate == nullptr)
        fail("no_such_plate", "Plate " + std::to_string(index) + " is missing");
    return plate;
}

} // namespace

void register_export_tools(CommandCatalog& catalog)
{
    NativeCommand export_cmd = change_tool(
        "export_gcode", L("Export G-code"), "Plates",
        "Write the current (or `plate`) plate's sliced G-code to <datadir>/mcp/out/<name>. `name` is a file name "
        "(letters, digits, space, '-', '_', '.'), never a path: with or without `.gcode` or `.gcode.3mf`; a bare "
        "stem becomes `<stem>.gcode`. Plain `.gcode` is a copy of the plate's working slice file (same bytes as "
        "`plate_list`'s `gcode_file`). `.gcode.3mf` is the plate-sliced archive File > Export plate sliced file "
        "writes. An existing file of that name is replaced only with `overwrite` true. Refused when the plate is "
        "not sliced, changed since, or not ready to export (not_sliced), for a plate that is not there (no_such_plate), and when "
        "something other than a plain file has the name (export_failed). Only these two file types are written, "
        "only into that folder. Never sends, prints, or opens another program.",
        object_schema({{"name", prop("string", "File name, with or without .gcode / .gcode.3mf.")},
                       {"overwrite", prop("boolean", "Replace an existing file of that name; default false.")},
                       {"plate", prop("integer", "Plate index; default is the current plate.")}},
                      {"name"}),
        [](const json& args, ToolContext& ctx) {
            std::string file_name;
            refuse_file(check_export_gcode_name(arg_string(args, "name"), file_name));
            const bool     overwrite = arg_bool(args, "overwrite", false);
            const fs::path dir       = mcp_out_dir();
            boost::system::error_code ec;
            fs::create_directories(dir, ec);
            if (!is_own_mcp_out(dir))
                fail("export_failed", "The data folder's mcp/out is not a plain folder of the data folder");
            const fs::path target = dir / path_from_utf8(file_name);
            const bool     as_3mf = ends_with_ci(file_name, ".gcode.3mf");
            return ToolResult::ok(ctx.run_ui([target, overwrite, as_3mf, args] {
                Plater&    plater = ui_plater();
                refuse_while_busy(plater);
                if (plater.model().objects.empty())
                    fail("empty_project", "The project is empty: there is nothing to export");
                PartPlate* plate = plate_for_export(plater, args);
                const int  index = plate->get_index();
                if (!plate->is_slice_result_ready_for_export())
                    fail("not_sliced", "Plate " + std::to_string(index) +
                                           " is not ready to export: call plate_slice first and fix any slice errors");
                // A plate that is not shown was not compared with the project since the last change.
                if (!plater.recheck_sliced_plates(index).ready())
                    fail("not_sliced", "Plate " + std::to_string(index) + " changed since it was sliced: call plate_slice again first");
                // Before an old file of that name is removed.
                if (plater.check_gcode_file_missing(index))
                    fail("not_sliced", "The G-code file of plate " + std::to_string(index) + " is gone: call plate_slice first");
                boost::system::error_code ig;
                // Review fix: checked again here, right before the write, and the target must be a plain file or
                // nothing. An existing file is removed before an overwrite, so a hard or symbolic link at the name
                // never carries the bytes elsewhere.
                if (!is_own_mcp_out(target.parent_path()))
                    fail("export_failed", "The data folder's mcp/out is not a plain folder of the data folder");
                const std::string prepared = prepare_output_file(target, overwrite);
                if (prepared == "exists")
                    fail("exists", "A file of that name is there already: pass overwrite: true, or another name");
                if (!prepared.empty())
                    fail("export_failed", prepared == "not_a_file" ? "Something other than a plain file has that name in mcp/out"
                                                                   : "The old file of that name could not be removed");
                if (as_3mf) {
                    const int result = plater.export_3mf(target,
                                                         SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode |
                                                             SaveStrategy::SkipModel,
                                                         index);
                    if (result < 0)
                        fail("export_failed", "The plate-sliced .gcode.3mf was not written");
                } else {
                    const std::string source = plate->get_tmp_gcode_path();
                    if (source.empty() || !fs::exists(path_from_utf8(source), ig))
                        fail("not_sliced", "Plate " + std::to_string(index) + " has no G-code file yet: call plate_slice first");
                    std::string error;
                    if (copy_file(source, path_to_utf8(target), error, false) != CopyFileResult::SUCCESS)
                        fail("export_failed", error.empty() ? "The G-code was not copied to mcp/out" : error);
                }
                json out{{"plate", index},
                         {"name", path_to_utf8(target.filename())},
                         {"path", path_to_utf8(target)},
                         {"bytes", fs::exists(target, ig) ? json(std::uintmax_t(fs::file_size(target, ig))) : json(nullptr)},
                         {"format", as_3mf ? "gcode.3mf" : "gcode"}};
                return out;
            }));
        });
    catalog.add(export_cmd);
}

}}} // namespace Slic3r::GUI::Mcp
