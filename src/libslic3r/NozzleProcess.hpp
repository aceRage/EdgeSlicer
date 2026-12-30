#ifndef slic3r_NozzleProcess_hpp_
#define slic3r_NozzleProcess_hpp_

// Per-nozzle process P1 (tests/design_per_nozzle_process.md, owner decisions 2026-10-29).
//
// A printer with several physical extruders (U1 T1-T4, H2D / H2C / X2D left and right) can take the
// speeds, accelerations and jerk of each extruder from its own process preset. The plate's process
// stays the process: layer height, walls, infill, line widths, supports and every other key come from
// it. A chosen per-nozzle process only fills that extruder's slots of per_nozzle_process_options()
// in Bambu's per-extruder slot layout (print_extruder_id / print_extruder_variant, design D1), which
// the slicer reads through process_config_idx().

#include "PrintConfig.hpp"

#include <map>
#include <string>
#include <vector>

namespace Slic3r {

class ConfigBase;
class DynamicPrintConfig;
namespace MultiNozzleUtils { class LayeredNozzleGroupResult; }

// The non-empty entries of nozzle_process_presets, or an empty list when it names none.
std::vector<std::string> nozzle_process_preset_names(const ConfigBase &config);
bool has_nozzle_process_presets(const ConfigBase &config);

// One extruder with a declared nozzle rack of two or more positions (extruder_max_nozzle_count > 1): the H3C, Bambu Studio
// 2.9.1's is_single_ext_multi_nozzle(). Its rack hotends are its tools.
bool single_extruder_nozzle_rack(const ConfigBase &printer_config);
// Whether the printer can take a process per nozzle: two or more physical extruders and not a single
// nozzle fed by several filaments (single_extruder_multi_material), or (H3C) one extruder with a nozzle rack
// (single_extruder_nozzle_rack, 2026-11-14 also a rack of one size): the extruder is tool T1, each other size of
// its rack a P9 size tool ("T1:0.8"). Pass a config with the project's rack (extruder_rack_nozzle_override)
// when there is one.
bool supports_nozzle_processes(const ConfigBase &printer_config);

// Per-nozzle process P2: whether filaments can be put on a nozzle of the user's choosing
// (filament_nozzle_assignment): a toolchanger (supports_nozzle_processes()) that is not one of Bambu's
// grouping machines (H2D / H2C / X2D route filaments with filament_map and their own grouping dialog).
bool supports_filament_nozzle_assignment(const DynamicPrintConfig &printer_config);
// The stored assignment for `filaments` filaments, 0 = the filament's own nozzle; an all-0 list is stored empty.
std::vector<int> filament_nozzle_assignment_stored(std::vector<int> assignment);
// The filament_nozzle_assignment entry for 0-based `filament` put on 1-based `tool`. 0 (unassigned) only when that reads back
// as `tool`: the filament's own tool while there are no more filaments than tools. With more filaments than tools an
// unassigned filament follows filament_map, so its own tool is stored as itself (owner bug 2026-11-08: a U1 with six
// filaments could not put filament 3 on T3, the 0 read back as filament_map's T2).
int filament_nozzle_assignment_value(size_t filament, int tool, size_t filament_count, size_t nozzle_count);

// The printer's filament routing layout: extruder count, rack sizes, one nozzle fed by many filaments. The project's
// filament -> extruder state (filament_map, side and rack pins, tool assignment, the synced device state) belongs to one
// layout; a printer of another layout (H3C one extruder + rack, H2C two extruders, U1 four toolheads) must not inherit it.
std::string filament_routing_layout(const ConfigBase &printer_config);
// Back to the defaults for `filament_count` filaments: what a fresh project has on any printer. Returns whether anything changed.
bool reset_filament_routing(DynamicConfig &project_config, size_t filament_count);
// A plate's or project's filament_map made before a filament was added or for another printer (an H2C map on a P3C):
// grows it to `filament_count` with the new filaments on extruder 1 (BambuStudio PartPlate::on_filament_added; never
// shrinks, a deleted filament's entry is erased where it is deleted) and turns a value outside 1..extruder_count into 1,
// as Print::apply does for the slice. Returns whether the map changed.
bool fit_filament_map(std::vector<int> &filament_map, size_t filament_count, size_t extruder_count);

// Copy each extruder's chosen process into that extruder's slots of per_nozzle_process_options() in
// `config` (a full print config). sources[e] is extruder e's process, nullptr for the plate's process.
//
// - The layout: the config's own print_extruder_id / print_extruder_variant when it covers exactly the
//   printer's extruders (the Bambu dual processes), else a new one with one slot per extruder and
//   process_flow_support mode ("Direct Drive Standard", "Direct Drive High Flow"; the U1).
// - A slot is filled from its source's value for the slot's flow mode (process_variant_fill_mode, D6):
//   the source's own slot of that extruder when the source has the same kind of layout, else its
//   process_flow_support column of that mode, else its first value.
// - Extruders without a chosen process keep printing what they printed before: the plate's flow-mode
//   column, unless the plate process was split per nozzle (process_extruder_values), whose slots are
//   kept as they are. Extruder 1's slots are kept either way, so filling twice changes nothing.
// - Sets process_extruder_values when the result really differs per extruder (so the slicer reads the
//   slots), leaves it as the plate had it otherwise.
// - P9: `filament_sources` (one entry per filament, nullptr = the plate's), when given, is the process each filament
//   prints with: a filament on an H2C rack slot with a process of its own. Its widths and region settings come from
//   it, and for each (extruder, source) that differs from its extruder's one slot per flow mode is added to the layout
//   right after that extruder's slots; nozzle_filament_process_slot points the filament at it (process_config_idx).
//   Without it the result is exactly P8's.
// Returns false (config untouched but for an empty nozzle_filament_process_slot, nozzle_filament_tool and per-filament width
// and region arrays) when no extruder has a source or the printer takes no process per nozzle (supports_nozzle_processes).
// - `rack_sources`, when given, are the processes of the rack's other sizes (nozzle_slot_tools): each filament's source is
//   then worked out here. On a two-nozzle Bambu printer a rack size a filament is pinned to gets its slots whether or not
//   the map has the filament there, and its values are kept (nozzle_tool_values), so the filament can move to it.
struct NozzleToolSource
{
    std::string               tool;    // nozzle_tool_entry_id
    const DynamicPrintConfig *process; // nullptr = the plate's
};
bool fill_nozzle_process_slots(DynamicPrintConfig &config, const std::vector<const DynamicPrintConfig *> &sources,
                               const std::vector<const DynamicPrintConfig *> *filament_sources = nullptr,
                               const std::vector<NozzleToolSource> *rack_sources = nullptr);

// Chip-scope fix (owner hand test 2026-11-04, H2C mixed rack): the per-filament arrays fill_nozzle_process_slots() writes
// (nozzle_*_line_width, nozzle_region_values, nozzle_filament_process_slot) are worked out for the filament map the config
// had then, and record per filament the tool they were for (nozzle_filament_tool). The GUI and the CLI apply the plate's own
// map (a manual grouping, the dual-nozzle confirm) only afterwards, so a filament the plate puts on another nozzle kept the
// widths of the old one (a 0.82 mm wall on the left 0.4 nozzle, refused by Print::validate; the project could never slice).
// This gives such a job the values the fill works out for the map it has now, from nozzle_tool_values (each extruder's and
// each rack size's, kept by the fill). Other printers have none; there each moved filament takes the entries of
// another filament worked out for its tool, else the plate's widths for its nozzle (nozzle_width_for, scaled to its size),
// the plate's region values and its extruder's slots.
// Returns whether an entry changed. Called by Print::apply() with the final config. Without sources the fill also empties the
// per-filament arrays (a project file carries those of the fill it was saved with).
bool realign_nozzle_filament_values(DynamicPrintConfig &config);
// nozzle_filament_process_slot for the flow types (filament_volume_type) `config` has now: the fill took each filament's slot
// for the type it had then, and the slice changes the type to that of the nozzle the grouping took. Each filament stays in the
// slots of its own process. Returns whether an entry changed.
bool follow_filament_flow_in_process_slots(ConfigBase &config);
// Mixed color sublayer (owner hand test on #937): the per-filament per-nozzle arrays (line widths, first-layer and fallback
// widths, region values, layer heights, process slots) have one entry per physical filament. A mixed (virtual) filament
// prints through its components' nozzle (nozzle_filament_of), so append one entry per mixed filament, copied from that
// component's entry: a region painted or assigned with a mixed filament then takes its components' nozzle process.
// No-op without per-nozzle processes or mixed filaments; arrays already longer than the physical count are left alone.
bool extend_nozzle_filament_values_to_mixed(DynamicPrintConfig &config);

// ---- Per-nozzle process P2: line widths per nozzle (design D8) ----
//
// FOrca 0b1f80cd22's technique (AGPL-3.0): resolve the width each nozzle's process gives a role, then write it
// into the region / object scalar the engine already reads, so no reader changes and a job without
// per-nozzle processes is untouched. The values travel per FILAMENT in the nozzle_*_line_width arrays of the
// region and object configs (index filament - 1).

// (array key, the role width key it stands for), the support one last.
const std::vector<std::pair<std::string, std::string>> &nozzle_line_width_keys();
// The 0-based nozzle 1-based `filament_id` prints on (physical_extruder_for_filament on a full config,
// filament_nozzle_assignment included).
size_t nozzle_for_filament(const ConfigBase &config, unsigned int filament_id);
// Writes the nozzle_*_line_width arrays of a full config: for each filament whose nozzle has a source process,
// that process's role width (its line_width when the role's is 0); every other filament the plate's width. All
// arrays are left empty when no filament's nozzle has a source. Called by fill_nozzle_process_slots(). Returns whether any entry was set.
bool fill_nozzle_line_widths(DynamicPrintConfig &config, const std::vector<const DynamicPrintConfig *> &sources,
                             const std::vector<const DynamicPrintConfig *> *filament_sources = nullptr);
// Layer-height guard (design D9, FOrca 0b1f80cd22's Tab rule, AGPL-3.0): one global layer height, held to the
// [min_layer_height, max_layer_height] of the SMALLEST nozzle that prints (`used_nozzles`, 0-based), not to the
// loosest limits of all nozzles. With uniform nozzles or no used nozzle known: the old rule, the smallest
// minimum and the largest maximum of all extruders.
void layer_height_limits_for_nozzles(const ConfigBase &printer_config, const std::vector<size_t> &used_nozzles, double &min_layer_height,
                                     double &max_layer_height);
// Stamps the arrays into the role widths, each through the filament that prints the role (PrintRegion::extruder).
void stamp_nozzle_line_widths(PrintRegionConfig &config);
void stamp_nozzle_line_widths(PrintObjectConfig &config);
// A painted region starts from its parent region's config, whose widths were stamped for the parent's filaments. Every
// role the paint moved to another filament takes that filament's nozzle width, unless the parent's width was set on the
// object, part, modifier or layer range instead of stamped (that one still wins). No-op without per-nozzle processes.
void restamp_painted_nozzle_line_widths(PrintRegionConfig &painted, const PrintRegionConfig &parent);

// The values a filament on extruder `extruder` reads for `key` in a filled config: what the G-code of
// that extruder will use. Test and UI helper.
std::string nozzle_process_value(const DynamicPrintConfig &config, const std::string &key, size_t extruder, bool high_flow);

// ---- One process with separate values per nozzle (the Speed page's Left / Right editing) ----

// Whether `process`'s nozzles can be edited separately on a printer with `extruders` extruders: two or more
// (P2). A process whose slot layout does not cover exactly those extruders gets one when it is split.
bool process_nozzles_splittable(const ConfigBase &process, size_t extruders);

// The Speed page's "Edit nozzles separately" / "Link nozzles" button (P2: testable enable rule).
enum class NozzleSplitControl {
    Hidden,     // fewer than two nozzles
    Split,      // enabled: "Edit nozzles separately"
    Link,       // enabled: "Link nozzles" (the process is split)
    OwnProcess, // disabled: the shown nozzle takes its speeds from its own process ("Speeds from")
};
NozzleSplitControl nozzle_split_control(size_t extruders, bool nozzle_has_own_process, bool split);
// Whether the slicer reads `process`'s extruder slots (process_extruder_values).
bool process_nozzles_split(const ConfigBase &process);
// The slot of `key` holding extruder `extruder`'s value for flow mode `mode` in a split process, or -1 when
// the process is not split or `key` is not a per-nozzle key of the layout's length.
int process_nozzle_slot(const ConfigBase &process, const std::string &key, size_t extruder, FilamentVolumeType mode);
// "Edit nozzles separately": spread every per-nozzle key over the layout (a vector a user preset cut short
// included), give every nozzle's Standard / High Flow slots the values it prints with now (the flow-mode
// column) and set process_extruder_values. Returns false (process untouched) when not splittable.
bool split_process_per_nozzle(DynamicPrintConfig &process, size_t extruders);
// "Apply to all nozzles": copy extruder `from`'s Standard / High Flow slots to every other extruder.
// Returns true when a value changed.
bool copy_nozzle_slots_to_all(DynamicPrintConfig &process, size_t from);
// "Link nozzles": every nozzle takes extruder `from`'s values and process_extruder_values is cleared, so
// the process is edited and sliced with one set of values again. A process split and linked back with
// unchanged values is the process it was (stock / older presets slice exactly as before).
// `reference` (the saved preset) gives back the shape of a key that splitting spread over the layout (a
// one- or two-value vector) when its linked values still fit that shape, so an unchanged process is
// exactly the saved one again. Returns false when the process was not split.
bool link_process_nozzles(DynamicPrintConfig &process, size_t from, const ConfigBase *reference = nullptr);

// ---- Per-nozzle process P5: one process with separate values per nozzle SIZE (the Speed page's size switch) ----
//
// The P4 slot model's diameter dimension (print_extruder_nozzle_diameter): one slot per (size, flow mode) for any
// tool, so a filament on a 0.6 nozzle reads the 0.6 values whichever tool it is on. Splitting per size and per
// nozzle (process_extruder_values) exclude each other.

// The distinct nozzle sizes of a printer: its heads and the nozzles of its racks, sorted.
std::vector<double> printer_nozzle_sizes(const ConfigBase &printer_config);
// The sizes a process is split into (its diameter slots), sorted; empty when it is not split by size.
std::vector<double> process_slot_diameters(const ConfigBase &process);
// The slot of `key` holding size `diameter`'s value for flow mode `mode` in a process split by size, else -1.
int process_diameter_slot(const ConfigBase &process, const std::string &key, double diameter, FilamentVolumeType mode);
// "Edit by nozzle size": one slot per size of `diameters` (two or more) and flow mode (process_flow_support), each
// starting from the value it prints with now. Returns false (process untouched) when the process is split per
// nozzle or already by size, or fewer than two sizes are given.
bool split_process_per_diameter(DynamicPrintConfig &process, std::vector<double> diameters);
// "Link nozzle sizes": back to one set of values, size `from`'s, in the shape the keys have in `reference` (the saved
// preset) when it is not split by size itself, else one value per flow mode. Returns false when not split by size.
bool link_process_diameters(DynamicPrintConfig &process, double from, const ConfigBase *reference = nullptr);

// ---- Per-nozzle process P6: every line width correct per nozzle on mixed-nozzle printers ----
//
// The width a role gets on a nozzle, in order of precedence:
//   1. The nozzle's own process ("Speeds from", nozzle_process_presets): that process's widths, as it has them (P2),
//      plus that process's own table entries (2.) for the nozzle. The nozzle's process is its process, for widths as
//      for speeds: the plate process's values for that nozzle, split per nozzle or per size, are not used (the Speed
//      page locks them for such a nozzle).
//   2. An explicit per-nozzle value of the plate process: process_nozzle_line_widths, the "Line widths per nozzle"
//      table. Entries use the filament_nozzle_variants selectors ("0.6: outer_wall_line_width=0.62 | T2: ..."); the
//      most specific one wins (tool and size, then tool, then size).
//   3. The plate's value: a percentage (or 0 = auto) resolves against the nozzle that prints the role, as always.
//   4. An absolute (mm) value on a printer with nozzles of two or more sizes is scaled by
//      nozzle diameter / line_width_reference_diameter(), the size the process's widths were made for.
//      A 0 role width stands for line_width and follows it. initial_layer_line_width 0 ("the role widths") and
//      bridge_line_width 0 ("auto") keep their meaning.
// On a printer with one nozzle size and no table entries nothing is resolved, so the G-code is unchanged.

// The process width keys resolved per nozzle: the Line width group, plus the locked-zag skin / skeleton widths.
const std::vector<std::string> &nozzle_width_option_keys();
// The nozzle diameter a process's absolute widths were made for: line_width_nozzle_diameter when set (> 0), else the
// first number of the printer's printer_variant ("0.4", "0.4+0.6": the nozzle the printer preset, and so the
// processes made for it, is for), else the first extruder's nozzle_diameter. 0 when none is known.
// Owner hand test 2026-12-03 (H2D 0.8 + 0.2 on the 0.4 printer preset): the finest nozzle's process on Plate
// (process_fits_finest_project_nozzle) is made for the finest size, not the printer_variant's, so that size is the
// reference then (finest_nozzle_plate_process_size).
double line_width_reference_diameter(const ConfigBase &config);
// The value process_nozzle_line_widths gives `key` on 1-based tool `tool` (0 = unknown) with a `diameter` nozzle;
// false when no entry matches.
bool process_nozzle_width_override(const ConfigBase &process, const std::string &key, int tool, double diameter, FloatOrPercent &out);
// The text with the entry of exactly this selector (1-based tool or 0, diameter or 0) setting `key` to `value`; an empty
// `value` removes it.
std::string set_process_nozzle_width(const std::string &text, int tool, double diameter, const std::string &key, const std::string &value);
// Every problem of a process_nozzle_line_widths text (unknown keys, values that are not widths, flow-type selectors);
// empty when it is valid.
std::vector<std::string> validate_process_nozzle_line_widths(const std::string &text);
// Why `value` is not a width for the table ("0.62", "105%", >= 0), or empty when it is one.
std::string validate_nozzle_width_value(const std::string &value);

enum class NozzleWidthSource {
    Plate,    // the plate process's value as it is (a percentage, auto, or the reference size's own value)
    Scaled,   // the plate's absolute value scaled to the nozzle's size
    Override, // an entry of process_nozzle_line_widths
};
struct NozzleWidth
{
    FloatOrPercent    value{ 0., false };
    NozzleWidthSource source{ NozzleWidthSource::Plate };
};
// The width `key` takes on 1-based tool `tool` (0 = any) with a `diameter` nozzle under the plate process of `config`
// (process and printer keys): rules 2-4 above. The Tab shows it as the effective value of a nozzle.
NozzleWidth nozzle_width_for(const ConfigBase &config, const std::string &key, int tool, double diameter);
// Print::apply: rules 1-4 per filament into the nozzle_*_line_width arrays of a full print config (rule 1 keeps the
// entries fill_nozzle_line_widths wrote for a filament whose nozzle has its own process). When no filament's width
// changes the arrays are left as they are and false is returned.
bool resolve_nozzle_line_widths(DynamicPrintConfig &config);
// The first-layer width of 1-based `filament`: its entry of nozzle_initial_layer_line_width, else the plate's.
ConfigOptionFloatOrPercent initial_layer_line_width_for_filament(const PrintConfig &config, unsigned int filament);
// The default width of 1-based `filament`: its entry of nozzle_line_width, else `object_width` (the object's line_width).
ConfigOptionFloatOrPercent line_width_for_filament(const PrintConfig &config, const ConfigOptionFloatOrPercent &object_width, unsigned int filament);

// ---- Per-nozzle process P8: a whole process profile per tool (owner design 2026-11-01) ----
//
// The Process tab leads with [Plate] [T1 0.4] [T2 0.6] ... Every tool has a process profile of its own:
//   - the one chosen for it (nozzle_process_presets, P1's key: one name per physical extruder), or
//   - none chosen: the plate's process when that is made for the tool's nozzle size (or for no particular size), else the
//     printer's system process for that size, picked automatically (pick_nozzle_process); when there is none the tool is
//     listed in nozzle_process_missing and slicing is refused (nozzle_process_missing_error).
// A tool's unsaved changes to its profile are a project key too (nozzle_process_edits, keyed by tool id).
//
// Which keys a tool's profile supplies (is_per_tool_process_option): the speed / acceleration / jerk keys (P1 slots), the line
// widths (P2 / P6 stamping) and every region setting (nozzle_region_option_keys: walls, infill, top / bottom, ironing, fuzzy
// skin, flow ratios...; stamped per role filament like the widths). Every other process key is plate-wide
// (is_plate_process_option): layer heights, print sequence, prime tower, supports, brim / skirt, seams, slow-down... The
// Plate entry edits those; a tool shows the Plate's values for them and an edit there writes the Plate's value.

// The generic id of a tool in nozzle_process_edits: "T1".."Tn" (1-based physical extruder). Rack slots (P9) can get ids
// of their own without changing the format.
std::string nozzle_tool_id(size_t extruder);
// The 0-based extruder of a "T<n>" id, -1 for any other id.
int         nozzle_tool_id_extruder(const std::string &id);
// The tool as messages name it: "T1", or "Left (T1)" / "Right (T2)" on Bambu's two-extruder machines.
std::string nozzle_tool_name(const ConfigBase &config, size_t extruder);

// The process region settings a tool's profile supplies besides speeds and widths, sorted.
const std::vector<std::string> &nozzle_region_option_keys();
bool                            is_nozzle_region_option(const std::string &key);
// Whether a process key comes from the tool's own profile (speeds, widths, region settings).
bool                            is_per_tool_process_option(const std::string &key);
// Whether a process key is plate-wide: one value for the whole plate, edited on Plate.
bool                            is_plate_process_option(const std::string &key);
// Owner report 2026-12-01: whether a changed process value is carried over when another process is picked (the automatic
// "transfer" of unsaved changes). The layer height is not: the new process is picked for its own, and carrying an edited
// 0.2 over kept a mixed H2D plate at 0.2 whichever finer process was chosen.
bool                            process_switch_carries_option(const std::string &key);
// Every plate-wide process key, sorted (the PR's list; tests).
std::vector<std::string>        plate_process_option_keys();

// Tool id -> the tool's unsaved changes (per-tool keys only).
using NozzleProcessEdits = std::map<std::string, DynamicPrintConfig>;
NozzleProcessEdits       parse_nozzle_process_edits(const std::vector<std::string> &entries);
NozzleProcessEdits       nozzle_process_edits(const ConfigBase &config);
// The stored form: one entry per tool with changes, "T2\nkey = value\n...", keys sorted.
std::vector<std::string> serialize_nozzle_process_edits(const NozzleProcessEdits &edits);
// The per-tool keys whose value in `edited` differs from `base`.
DynamicPrintConfig       nozzle_process_diff(const DynamicPrintConfig &edited, const DynamicPrintConfig &base);
// A tool's effective process: `base` (its profile) with `edits` applied to its per-tool keys, and the plate-wide keys from
// `plate`.
DynamicPrintConfig       nozzle_tool_process(const DynamicPrintConfig &plate, const DynamicPrintConfig &base, const DynamicPrintConfig *edits);

// ---- Layer height per nozzle (H3C fix 2026-11-06, on top of the AdaptiveLayerMerge band planner) ----
//
// layer_height stays plate-wide: the plate's layer height is the grid every object is sliced on, and the finest nozzle prints
// it. On a plate whose filaments print through nozzles of different sizes a coarser nozzle stacks several grid layers into one
// slab (PrintObject::compute_adaptive_merge_groups); by default as many as its size is to the finest nozzle's. A process CHOSEN
// for that nozzle (not one picked automatically for its size) sets the slab height instead: its own layer_height, in whole grid
// layers, held to the nozzle's printable window. So a 0.40 mm process on the 0.8 nozzle of a 0.2 mm plate prints 0.4 mm slabs,
// and a 0.24 mm one prints every 0.2 mm layer.
//
// Records the layer height of `chosen` (the tool's chosen process) in `tool` (its effective process, nozzle_tool_process) as
// nozzle_layer_height (one value) when it differs from the plate's layer height `tool` holds; removes it otherwise.
void   set_nozzle_tool_layer_height(DynamicPrintConfig &tool, const ConfigBase &chosen);
// Writes nozzle_layer_height of a full config: per filament the value its source process recorded, 0 = none; empty when no
// filament's source has one. Called by fill_nozzle_process_slots(). Returns whether any entry is set.
bool   fill_nozzle_layer_heights(DynamicPrintConfig &config, const std::vector<const DynamicPrintConfig *> &sources,
                                 const std::vector<const DynamicPrintConfig *> *filament_sources = nullptr);
// The layer height 1-based `filament_id`'s chosen process asks for, 0 when none.
double nozzle_layer_height_for_filament(const ConfigBase &config, unsigned int filament_id);
// The band size of a nozzle coarser than the plate's finest one: `target_height` in whole `base_layer_height` layers, grown to
// `min_height` and held to `max_height` as adaptive_layer_band_size() does; `ratio_band_size` (the size rule) when there is
// no target. 1 = the nozzle prints every layer.
size_t nozzle_process_band_size(double target_height, size_t ratio_band_size, double base_layer_height, double min_height, double max_height);

// A process that may be picked automatically for a tool (one cut for its nozzle size and printer).
struct NozzleProcessCandidate
{
    std::string name;
    double      layer_height{ 0. };
    bool        system{ false };
};
// The automatic choice: system presets first, then the plate's quality word ("Standard", "Strength"...), then the layer
// height nearest the plate's, then "Standard", then by name. Empty when there is no candidate.
std::string pick_nozzle_process(std::vector<NozzleProcessCandidate> candidates, double plate_layer_height, const std::string &plate_name);
// Owner hand test 2026-12-03: the process that replaces one made for another nozzle size (a project saved with a 0.4 process
// on the Plate of a mixed 0.8 + 0.2 H2D). `candidates` fit the nozzle. The one with the old process's layer height, a user
// preset before a system one (then by name); else `default_name` (the nozzle's printer variant's default process) when it is a
// candidate; else the automatic choice (pick_nozzle_process). Empty when there is no candidate.
std::string choose_process_replacement(const std::vector<NozzleProcessCandidate> &candidates, double layer_height,
                                       const std::string &default_name);

// Writes nozzle_region_values of a full config: for each filament the region settings of its tool's process (nullptr = the
// plate's) for every region key some tool's process sets differently from the plate; empty when none does. Called by
// fill_nozzle_process_slots(). Returns whether any key differs.
bool fill_nozzle_region_values(DynamicPrintConfig &config, const std::vector<const DynamicPrintConfig *> &sources,
                               const std::vector<const DynamicPrintConfig *> *filament_sources = nullptr);
// Stamps nozzle_region_values into the region's settings, each key through the filament of its role: top / bottom / solid /
// bridge / ironing settings through the solid infill filament, other infill settings through the sparse infill filament,
// everything else through the wall filament.
void stamp_nozzle_region_values(PrintRegionConfig &config);
// A painted region starts from its parent region's config, whose region settings were stamped for the parent's filaments.
// Every role the paint moved to another filament takes that filament's tool settings (wall loops, infill pattern...), unless
// the parent's value was set on the object, part, modifier or layer range instead of stamped (that one still wins; a value
// set there that equals the parent tool's own cannot be told apart and follows the paint). No-op without per-nozzle processes.
void restamp_painted_nozzle_region_values(PrintRegionConfig &painted, const PrintRegionConfig &parent);

// Validation messages that name the tool, its size and the setting (owner design E).
std::string nozzle_layer_height_error(const ConfigBase &config, unsigned int filament_id, bool first_layer, double layer_height, double nozzle);
std::string nozzle_process_missing_error(const ConfigBase &config, size_t extruder);

// ---- Per-nozzle process P9: H2C rack nozzle sizes as tools (owner 2026-11-01, grouped by size 2026-11-02) ----
//
// An extruder whose rack lists two or more nozzles (rack_slot_count, ToolSlots.hpp) shows each nozzle SIZE of its rack as a tool:
// the extruder itself stands for its mounted size (id "T2", as in P8), each other size is a tool of its own (id "T2:0.6"). The
// Process tab's selector reads "Plate | Left 0.4 | Right 0.4 | Right 0.6"; a rack of one size adds nothing. Storage, beside P8's:
//   - nozzle_slot_process_presets: the profile chosen for a size tool, the id "T2:0.6" then the name on the next line (none = the
//     plate's when it fits that size, else the system process of that size picked automatically, as for an extruder);
//   - nozzle_process_edits: a size tool's unsaved changes under its id "T2:0.6" (builds without P9 ignore such ids);
//   - filament_rack_nozzle_slot (ToolSlots.hpp): the rack slot a filament is pinned to (its size, and its nozzle).
// A filament on a rack extruder prints with the process of its size: fill_nozzle_process_slots() takes per-filament sources.

// "T2:0.6": extruder 2 (1-based), its rack's 0.6 mm nozzles.
std::string nozzle_size_group_id(size_t extruder, double diameter);
// The 0-based extruder and the size of a "T<n>:<size>" id; false for any other id (a "T<n>" id included).
bool        parse_nozzle_size_group_id(const std::string &id, size_t &extruder, double &diameter);
// H3C slot process groups (owner 2026-11-14): "T1.9", rack slot 9 of extruder 1 as a tool of its own (split_rack_slots,
// ToolSlots.hpp: a slot a filament is pinned to, or of another nozzle type). Stored like a size tool's id.
std::string nozzle_rack_slot_tool_id(size_t extruder, int slot);
// The 0-based extruder and the 1-based slot of a "T<n>.<slot>" id; false for any other id.
bool        parse_nozzle_rack_slot_tool_id(const std::string &id, size_t &extruder, int &slot);
// Whether `id` names a rack tool: a size tool ("T2:0.6") or a slot tool ("T1.9").
bool        is_nozzle_rack_tool_id(const std::string &id);

// One entry of the Process tab's selector: an extruder (slot 0, its mounted size), another nozzle size of its rack, or (H3C) one
// rack slot split off its size group.
struct NozzleToolEntry
{
    size_t extruder{ 0 };
    int    slot{ 0 };      // 1-based index of the extruder's rack tools, 0 = the extruder itself
    double diameter{ 0. }; // the nozzle size (the project's)
    int    rack_slot{ 0 }; // H3C: the 1-based rack slot of a slot tool ("T1.9"), 0 = a size group or the extruder
};
// The selector's entries in order: per extruder the extruder, then its rack's other sizes when it shows its rack, then (H3C) its
// split rack slots. The extruder and the size groups cover the slots that are not split off.
std::vector<NozzleToolEntry> nozzle_tool_entries(const ConfigBase &printer_config);
// The rack size entries only (in nozzle_tool_entries order).
std::vector<NozzleToolEntry> nozzle_slot_tools(const ConfigBase &printer_config);
// "T1", "T2:0.6" or "T1.9".
std::string nozzle_tool_entry_id(const NozzleToolEntry &entry);
// "Left (T1)", "Right 0.6", "T2 0.6", "T3", "T1 slot 9".
std::string nozzle_tool_entry_name(const ConfigBase &config, const NozzleToolEntry &entry);
// The rack tool 1-based `filament_id` prints with ("T2:0.6", "T1.9"), "" when it prints with its extruder's process (no rack
// shown, or the extruder's mounted size and no split slot).
std::string nozzle_filament_group_id(const ConfigBase &config, unsigned int filament_id);
// The tool a filament prints with, as messages name it and as jump ids carry it.
std::string nozzle_filament_tool_name(const ConfigBase &config, unsigned int filament_id);
std::string nozzle_filament_tool_id(const ConfigBase &config, unsigned int filament_id);

// nozzle_slot_process_presets as tool id -> process name, and back (entries with an empty name or a bad id are dropped).
std::map<std::string, std::string> nozzle_slot_process_names(const ConfigBase &config);
std::vector<std::string>           serialize_nozzle_slot_process_names(const std::map<std::string, std::string> &names);
// A size tool's version of nozzle_process_missing_error().
std::string nozzle_size_group_missing_error(const ConfigBase &config, size_t extruder, double diameter);

// ---- Safety net: the grouping and the nozzle the walls were cut for ----
//
// The slice's grouping must print each filament with the nozzle its walls were cut for. An automatic map is decided before the
// cut for that (Print::apply(), FilamentMapDecision.hpp), but the two can still differ: Nozzle Manual without rack pins, which
// is regrouped after the cut, or an early decision that failed. Returns a message when the nozzle that prints has another size,
// or a process that would have cut other lines; empty otherwise. `full_config` holds the per-filament values the slice was cut
// with.
std::string grouped_extruder_mismatch(const PrintConfig &config, const ConfigBase &full_config,
                                      const MultiNozzleUtils::LayeredNozzleGroupResult &group);

} // namespace Slic3r

#endif // slic3r_NozzleProcess_hpp_
