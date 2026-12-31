#ifndef slic3r_NozzleOverride_hpp_
#define slic3r_NozzleOverride_hpp_

// Per-nozzle process P7: every tool's nozzle size set independently (owner requirement 2026-10-31: "set all 4
// nozzles on the U1 to different sizes or to whichever size we want independently, same for Bambu and other brands").
//
// The printer preset stays what it is ("Snapmaker U1 (0.4 nozzle)", "Bambu Lab H2D 0.4 nozzle"). The size each tool
// really carries is a PROJECT key, nozzle_diameter_override: one value per physical extruder, 0 = the printer preset's
// nozzle_diameter for that extruder. It is stored in the 3MF's project settings and remembered per printer model in
// the app config, like the other per-nozzle project keys (nozzle_process_presets, filament_nozzle_assignment).
//
// Print::apply() writes the effective sizes into nozzle_diameter (apply_nozzle_diameter_override) before anything
// reads it, so everything P2 / P4 / P5 / P6 resolve per nozzle follows: process selection by size, per-nozzle filament
// values by size, P6 line widths (mm widths scaled from the reference nozzle, also on a printer with one size), the
// smallest-nozzle layer guard, the mixed-width prime towers, flow and volumetric limits, the G-code's config block and
// the 3MF's slice_info. Without an override nothing changes: the G-code is byte-identical.

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r {

class ConfigBase;
class DynamicPrintConfig;
namespace DualNozzleSync { struct PrinterState; }
struct RackNozzle; // ToolSlots.hpp

// The project key.
inline constexpr const char *NOZZLE_DIAMETER_OVERRIDE_KEY = "nozzle_diameter_override";

// The stored override values (0 = the preset's size), or an empty list when the key is missing.
std::vector<double> nozzle_diameter_override_values(const ConfigBase &config);
// True when any extruder's size is overridden (a value > 0).
bool has_nozzle_diameter_override(const ConfigBase &config);
// `preset` (one size per extruder) with every override entry > 0 put over it. Entries past the preset's extruder
// count are ignored; extruders without an entry keep the preset's size.
std::vector<double> nozzle_diameters_with_override(std::vector<double> preset, const std::vector<double> &override_values);
// The sizes a config's extruders print with: its nozzle_diameter with its nozzle_diameter_override applied.
std::vector<double> effective_nozzle_diameters(const ConfigBase &config);
// Print::apply: nozzle_diameter becomes the effective sizes. max_layer_height (and min_layer_height where it would
// exceed the new maximum) of an extruder whose size changed is scaled by new / old size, the ratio every printer
// preset family keeps between its nozzle variants. Returns true when nozzle_diameter changed.
bool apply_nozzle_diameter_override(DynamicPrintConfig &config);

// The stored form of an override: { 0 } (unused) when every entry is 0 or equals the preset's size, else the values
// as they are (one per extruder, zeros where the preset's size is kept).
std::vector<double> nozzle_diameter_override_stored(std::vector<double> values, const std::vector<double> &preset);
// The stored override after setting 0-based `tool` to `diameter` (0 = back to the preset's size).
std::vector<double> set_tool_nozzle_diameter(std::vector<double> override_values, const std::vector<double> &preset, size_t tool,
                                             double diameter);

// The sizes a tool picker offers: the standard 0.2 / 0.4 / 0.6 / 0.8, every size the printer's presets name in their
// printer_variant ("0.25", "0.4+0.6"), and the sizes in `current` (the preset's and the override's). Sorted, unique.
std::vector<double> nozzle_size_choices(const std::vector<double> &current, const std::vector<std::string> &printer_variants);
// The numbers in a printer_variant ("0.4+0.6" -> 0.4, 0.6); empty when it names none.
std::vector<double> printer_variant_sizes(const std::string &printer_variant);
// Owner report 2026-12-01: a project whose sizes mix nozzle sizes on a one-size printer preset (H2D 0.4 preset carrying a 0.8 and
// a 0.2) takes the finest nozzle's process on Plate. Whether a process listing `compatible_printers` is such a process for the
// system printer `printer_system_name`: one of them is the same printer by name with the finest size ("Bambu Lab H2D 0.2 nozzle"
// for "Bambu Lab H2D 0.4 nozzle" with 0.8 / 0.2). `effective_sizes` are the project's (preset with the override).
bool process_fits_finest_project_nozzle(const std::vector<std::string> &compatible_printers, const std::string &printer_system_name,
                                        const std::vector<double> &effective_sizes);
// The nozzle size a Plate process is made for on a project whose nozzle sizes (`effective_sizes`, preset with the override) differ
// from its printer preset's one size (`preset_sizes`): the finest one when the sizes mix (owner report 2026-12-01), and their one
// size when every nozzle carries the same size other than the preset's (owner bug 2026-12-14: an H2D 0.4 preset set to two 0.8
// nozzles listed the 0.4 processes after "Use one process"). 0 when the project carries the preset's size or the preset itself
// mixes sizes (U1 0.4+0.6 has processes of its own).
double project_plate_nozzle_size(const std::vector<double> &preset_sizes, const std::vector<double> &effective_sizes);
// Owner hand test 2026-12-03: the finest nozzle size when a full / slicing config is such a project (a printer_variant of one
// size, nozzle sizes that mix or, on a printer with per-nozzle processes, one other size: project_plate_nozzle_size) and its Plate process is made for that finest size, by the printers it names
// (print_compatible_printers, else print_settings_id or its inherits: "... @BBL H2D 0.2 nozzle"). 0 otherwise. The process's mm
// widths are for that size (line_width_reference_diameter).
double finest_nozzle_plate_process_size(const ConfigBase &config);

// App config text: "0.2,0.4,0.6,0.8" (0 kept for extruders on the preset's size); empty for an unused override.
std::string serialize_nozzle_diameter_override(const std::vector<double> &values);
// The values of serialize_nozzle_diameter_override's text; empty when the text is empty or not a list of sizes.
std::vector<double> parse_nozzle_diameter_override(const std::string &text);

// "Sync from printer": the override that makes the effective sizes what the printer reported. `reported` holds one
// size per extruder in extruder order, 0 where the printer did not report one (that extruder keeps its current
// effective size). Stored form (nozzle_diameter_override_stored) against `preset`.
std::vector<double> nozzle_diameter_override_from_reported(const std::vector<double> &preset, const std::vector<double> &current_override,
                                                           const std::vector<double> &reported);

// A tool whose sliced size differs from the size the printer reports.
struct NozzleSizeMismatch
{
    size_t tool{ 0 };       // 0-based extruder
    double sliced{ 0. };    // the size the job was sliced for
    double reported{ 0. };  // the size the printer reports
};
// The 0-based extruders the filaments a plate uses print on, each once, for `used_tools` below. `used_filaments` are filament
// numbers (1-based, PartPlate::get_used_extruders()), `filament_map` the 1-based extruder per filament the plate was sliced
// with. Without a map entry a filament prints on the tool of its own number (a toolchanger); one extruder prints them all.
std::vector<size_t> extruders_of_used_filaments(const std::vector<int> &used_filaments, const std::vector<int> &filament_map, size_t extruders);
// The tools of `used_tools` (0-based; empty = every tool) whose `sliced` size differs from `reported`. A reported
// size of 0 (unknown) or a tool the printer did not report never mismatches.
std::vector<NozzleSizeMismatch> nozzle_size_mismatches(const std::vector<double> &sliced, const std::vector<double> &reported,
                                                       const std::vector<size_t> &used_tools = {});
// "T2 0.6 mm (printer: 0.4 mm), T4 ..." with 1-based tools.
std::string describe_nozzle_size_mismatches(const std::vector<NozzleSizeMismatch> &mismatches);

// ---- What a Bambu printer reports (DualNozzleSync::PrinterState, the H2D / H2C / X2D push) ----
// The size of the nozzle mounted on each logical extruder, 0 where it is not reported.
std::vector<double> reported_extruder_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders);
// Every size each logical extruder can print with: its mounted nozzle plus the usable nozzles of its rack (H2C).
std::vector<std::vector<double>> reported_available_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders);
// Rack printers (H2C): the used tools whose sliced size is none of the sizes the printer has for that extruder (an
// extruder that reported nothing never mismatches). The printer swaps rack nozzles itself, so the mounted nozzle being
// another size is no mismatch.
std::vector<NozzleSizeMismatch> rack_nozzle_size_mismatches(const std::vector<double> &sliced,
                                                            const std::vector<std::vector<double>> &available,
                                                            const std::vector<size_t> &used_tools = {});
// ---- Before a sliced job is sent: one rule for the send dialog, "send to several printers" and the phone / hub sends ----
struct SendNozzleCheck
{
    enum class Level {
        Ok,     // the sizes match, or the printer did not report them (unknown never holds a send up)
        Warn,   // another size is mounted: said, and the person may go on (they can know better than the printer's memory)
        Refuse, // the job needs a rack nozzle the printer does not have
    };
    Level                           level{ Level::Ok };
    std::vector<NozzleSizeMismatch> sizes;
    std::vector<std::string>        slots; // rack_slot_send_problems(), whole sentences
};
// `sliced`: the size of each logical extruder in the job; `available`: per logical extruder every size the printer can print
// with, the mounted nozzle first (reported_available_nozzle_sizes()), empty = not reported; `used_extruders`: the 0-based ones
// the job prints with (none: nothing to compare). A `rack_printer` changes nozzles itself, so there any of its nozzles will do.
// A two-extruder rack printer (H2C) refuses; one extruder with a rack (H3C) only warns, its size there being the preset's
// name for the printer and not what every filament prints with.
SendNozzleCheck check_send_nozzles(const std::vector<double> &sliced, const std::vector<std::vector<double>> &available,
                                   const std::vector<size_t> &used_extruders, bool rack_printer,
                                   const std::vector<std::string> &slot_problems = {});
// The same finding as one English sentence without a full stop, for the phone and the hub ("this job was sliced for a 0.4 mm
// nozzle on the left extruder, and Workshop H2D has 0.6 mm there"). Empty when the level is Ok.
std::string send_nozzle_sentence(const SendNozzleCheck &check, const std::string &printer_name, bool two_extruders);

// Per-nozzle process P9 ("Sync from printer" for rack slots): per logical extruder with a rack, its mounted nozzle's size
// followed by the usable rack nozzles in rack position order; empty for an extruder without rack nozzles.
// rack_override_from_reported() (ToolSlots.hpp) turns it into the project's rack texts.
std::vector<std::vector<double>> reported_rack_layout(const DualNozzleSync::PrinterState &state, size_t extruders);
// The same nozzles with their reported types (owner bug 2026-11-07: an H3C sync must bring each slot's type too).
// Every RackNozzle has volume_given set. A positional rack (H3C: rack nozzles carry their rack position, none is
// mounted) lists position n at index n, with a RackNozzle of diameter 0 for a position it did not report (empty or
// unusable); trailing positions it did not report are left out.
std::vector<std::vector<RackNozzle>> reported_rack_nozzles(const DualNozzleSync::PrinterState &state, size_t extruders);
// "Sync nozzle sizes": each logical extruder's size, the mounted nozzle's (reported_extruder_nozzle_sizes), else the first
// usable rack position's (H3C: nothing is mounted between prints, every nozzle sits in the rack); 0 where neither.
std::vector<double> reported_sync_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders);

} // namespace Slic3r

#endif // slic3r_NozzleOverride_hpp_
