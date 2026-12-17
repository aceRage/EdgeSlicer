#ifndef slic3r_GCode_PostProcessor_hpp_
#define slic3r_GCode_PostProcessor_hpp_

#include <functional>
#include <string>
#include <vector>

#include "../libslic3r.h"
#include "../PrintConfig.hpp"

namespace Slic3r {

// Cross-layer injection: the plugin layer registers a dispatcher that runs
// SlicingPipelinePluginCapability at psGCodePostProcess. libslic3r stays free of pybind11.
using GCodePostProcessPluginFn = std::function<void(const std::string& gcode_path,
                                                    const std::string& host,
                                                    const std::string& output_name,
                                                    const DynamicPrintConfig& config,
                                                    const std::function<bool()>& canceled)>;
void set_gcode_post_process_plugin_fn(GCodePostProcessPluginFn fn);

// Run post processing script / scripts if defined.
// Returns true if a post-processing script was executed.
// Returns false if no post-processing script was defined.
// A failure of the scripts, or of the file work around them, throws Slic3r::ExportError: it fails this export or
// upload, not the slice. A cancel, a fatal error and running out of memory keep their own exceptions.
// host is one of "File", "PrusaLink", "Repetier", "SL1Host", "OctoPrint", "FlashAir", "Duet", "AstroBox" ...
// If make_copy, then a temp file will be created for src_path by adding a ".pp" suffix and src_path will be updated.
// In that case the caller is responsible to delete the temp file created.
// output_name is the final name of the G-code on SD card or when uploaded to PrusaLink or OctoPrint.
// If uploading to PrusaLink or OctoPrint, then the file will be renamed to output_name first on the target host.
// The post-processing script may change the output_name.
extern bool run_post_process_scripts(std::string &src_path, bool make_copy, const std::string &host, std::string &output_name, const DynamicPrintConfig &config, std::function<bool()> canceled = {});

inline bool run_post_process_scripts(std::string &src_path, const DynamicPrintConfig &config)
{
	std::string src_path_name = src_path;
	return run_post_process_scripts(src_path, false, "File", src_path_name, config);
}

// EdgeSlicer, "Run post-processing after slicing" (owner 2026-12-01, tests/design_postprocess_preview.md addendum).
// True when there is something for run_post_process_scripts() to run: a non-blank post_process line, or a selected
// slicing pipeline plugin while the plugin dispatcher is registered.
bool has_post_processing(const DynamicPrintConfig &config);

// Whether a plate's G-code is post-processed in place right after slicing, so the preview reads the edited file
// and every export, upload and packed .gcode.3mf uses it as it is. Bambu printers always do (their send path needs
// it); other printers follow the GUI preference "post_process_after_slicing" (default on) or the CLI switch.
inline bool post_process_after_slicing(bool is_bbl_printer, bool preference_on) { return is_bbl_printer || preference_on; }

// Runs the scripts and plugins in place on the G-code at gcode_path, the file the preview maps, with host "File" and
// SLIC3R_PP_OUTPUT_NAME = seen_output_name. On return requested_output_name holds the output name after the run:
// seen_output_name, or the name a script asked for through "<gcode>.output_name" (Prusa rename channel). The rename is
// not applied here: the export or upload applies it with apply_slice_time_rename().
// Returns false when nothing was configured. Throws like run_post_process_scripts().
bool run_post_process_after_slicing(const std::string &gcode_path, const std::string &seen_output_name, const DynamicPrintConfig &config,
                                    std::function<bool()> canceled, std::string &requested_output_name);

// The export path or print host upload path after a rename a script asked for at slice time.
// target: where the export or upload goes now (the user's file name, or the upload name on the host).
// seen: the SLIC3R_PP_OUTPUT_NAME the script saw at slice time; requested: what it asked for.
// No rename (requested empty or equal to seen): target. A file export (target_is_file) of a rename inside the folder
// the script saw (a bare file name, or a full path in that folder) keeps the target's folder and takes the new file
// name; a rename into another folder is used as it is. An upload keeps the target's folder on the host and takes
// only the new file name.
std::string apply_slice_time_rename(const std::string &target, const std::string &seen, const std::string &requested, bool target_is_file);

// BBS
extern void gcode_add_line_number(const std::string &path, const DynamicPrintConfig &config);

// True when G-code packed into a .gcode.3mf should run post-processing scripts.
// with_gcode / skip_static are the SaveStrategy bits: backups (SkipStatic) do not pack G-code.
// BBL printers already post-process the mapped temp file after slicing, so they are skipped.
bool should_post_process_packed_gcode(bool with_gcode, bool skip_static, PrinterTechnology tech, bool is_bbl_printer);

// One plate's G-code path (rewritten to the post-processed copy when a script ran) and the
// Print's full_print_config. Untrusted 3MF scripts must already have been stripped from that
// config (UntrustedSettingsGuard / neutralize_settings, Edge #123); this does not re-read a 3MF.
struct PackedGcodePlate
{
    std::string              *gcode_file { nullptr };
    const DynamicPrintConfig *config { nullptr };
    // The plate's G-code was already post-processed in place after slicing (Print::gcode_post_processed()):
    // it is packed as it is, so the scripts never run twice on it.
    bool                      post_processed { false };
};

// Run post-processing on a copy of each plate's G-code (the viewer's mapping stays on the
// original). Host is always "File"; a script rename of output_name is ignored for 3mf.
// Appends copy paths to tmp_files as they are created so the caller can delete them on
// success and on exception. Throws RuntimeError if a script fails.
void post_process_packed_gcodes(std::vector<PackedGcodePlate> &plates, const std::string &output_name, std::vector<std::string> &tmp_files);

} // namespace Slic3r

#endif /* slic3r_GCode_PostProcessor_hpp_ */
