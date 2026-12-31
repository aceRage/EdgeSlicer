#ifndef slic3r_ToolSlots_hpp_
#define slic3r_ToolSlots_hpp_

// Per-nozzle process P4: the generic N-tool model (tests/design_per_nozzle_process.md "P4: Generic N-tool",
// spec docs/superpowers/specs/2026-09-07-mixed-nozzle-sizes.md "Phase 4" / "Phase 5").
//
// 1. A per-tool slot model. Bambu's process layout (print_extruder_id / print_extruder_variant) names one slot per
//    (extruder, variant). P4 adds a diameter dimension (print_extruder_nozzle_diameter) and lets a slot stand for
//    any tool (id 0), so one process can carry values per (tool, flow type, nozzle diameter). A filament reads the
//    slot of the nozzle it prints on. It applies when the process has diameter slots, or on a printer that opts in
//    (tool_slot_model), where it replaces process_flow_support for processes with a layout.
// 3. Rack nozzle diameters (H2C): extruder_rack_nozzle_diameter declares the rack's nozzles, and
//    filament_rack_nozzle_diameter the size each filament prints with. Flow takes that size; the nozzle grouping is
//    made to honour it on every layer (pin_rack_nozzle_diameters) and checked per layer afterwards.
// 4. Per-nozzle filament values: filament_nozzle_variants, resolved into the filament's own values when the print
//    is applied (resolve_filament_nozzle_variants).
// 5. physical_nozzle_properties: the fitted nozzles declared in the G-code.
// 7. The G-code's tool numbers follow filament_nozzle_assignment (filament_output_tools).
//
// Every rule here is a no-op without the new keys, so stock jobs slice exactly as before.

#include "PrintConfig.hpp"

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

class ConfigBase;
class DynamicPrintConfig;

namespace MultiNozzleUtils {
struct NozzleInfo;
struct NozzleGroupInfo;
class LayeredNozzleGroupResult;
} // namespace MultiNozzleUtils

// Two nozzle diameters are the same nozzle size (0.001 mm tolerance).
bool same_nozzle_diameter(double a, double b);

// ---- 1. The per-tool slot model ------------------------------------------------------------------------------

struct ToolSlot
{
    int    tool{0};       // 1-based tool, 0 = any tool
    int    flow_mode{-1}; // fvtStandard / fvtHighFlow, -1 = a variant without a flow mode (E3D, TPU High Flow)
    double diameter{0.};  // the nozzle diameter the slot is for, 0 = any
};

struct ToolSlotKey
{
    size_t tool{0};               // 0-based tool
    int    flow_mode{fvtStandard}; // the filament's flow type
    double diameter{0.};          // the nozzle's diameter
};

// The slots of a process: print_extruder_id / print_extruder_variant (same length) and, when it has that length,
// print_extruder_nozzle_diameter. Empty when there is no such layout.
std::vector<ToolSlot> process_tool_slots(const ConfigBase &config);
// Whether a process carries the diameter dimension: print_extruder_nozzle_diameter of the layout's length with at
// least one entry above 0.
bool process_has_diameter_slots(const ConfigBase &config);
// The printer's opt-in to the slot model (tool_slot_model).
bool tool_slot_model_enabled(const ConfigBase &config);
// Whether process values are read through the slot model: diameter slots, or a layout on an opted-in printer.
bool tool_slot_model_active(const ConfigBase &config);
// The best slot for `key`, -1 when none fits. A slot fits when its tool is the key's (or any) and its diameter is
// the key's (or any); among those the more specific wins: tool, then diameter, then flow mode (a slot of another
// flow mode is the last resort, one of the right mode or without a mode comes first). Ties go to the first slot.
int match_tool_slot(const std::vector<ToolSlot> &slots, const ToolSlotKey &key);
// The flow mode filament `filament_idx` (0-based) slices with (filament_volume_type).
int filament_flow_mode(const ConfigBase &config, unsigned int filament_idx);
// The slot of an option of `opt_size` values that filament `filament_idx` (0-based) reads under the slot model, or
// -1 when the slot model does not apply (the caller then takes the P1 / flow-mode rule).
int tool_slot_for_filament(const ConfigBase &config, size_t opt_size, unsigned int filament_idx);
// Builds the slot layout of a process from (tool, variant, diameter) triples; test and profile helper.
void set_process_tool_slots(DynamicPrintConfig &config, const std::vector<int> &tools, const std::vector<std::string> &variants,
                            const std::vector<double> &diameters);

// ---- 3. Rack nozzle diameters (H2C) -----------------------------------------------------------------------------

struct RackNozzle
{
    double           diameter{0.};
    NozzleVolumeType volume_type{nvtStandard};
    bool             volume_given{false}; // ":<flow>" was written
};

// "0.4,0.4,0.2:high_flow" -> its nozzles; entries that are not a positive number are skipped.
std::vector<RackNozzle> parse_rack_nozzles(const std::string &text);
// The rack nozzles of each extruder (an empty list for an extruder without a rack). The project's rack text
// (extruder_rack_nozzle_override) wins, then the printer preset's (extruder_rack_nozzle_diameter), then the machine's
// default rack (default_rack_nozzle_text).
std::vector<std::vector<RackNozzle>> extruder_rack_nozzles(const ConfigBase &config);
// The rack an extruder has when neither the project nor the printer preset sets one: extruder_max_nozzle_count slots of
// the extruder's nozzle size ("0.4,0.4,...,0.4:tpu285,0.4" on the H3C 0.4, six 0.4 on the H2C right), the per-slot
// types from a default_nozzle_volume_type list that has one entry per slot (Bambu Studio 2.9.1). Empty for an extruder
// without a rack (count < 2) or a Hybrid one (that rack comes from extruder_nozzle_stats).
std::string default_rack_nozzle_text(const ConfigBase &config, size_t extruder);
// Whether some extruder's rack holds nozzles of more than one diameter.
bool has_mixed_rack_diameters(const ConfigBase &config);
// P5 (the Printer tab's rack field): why one extruder's extruder_rack_nozzle_diameter text is wrong, or empty when
// it is fine (an empty text is). `extruder_diameter` (the extruder's nozzle_diameter, 0 = unknown) must be one of
// the rack's sizes.
std::string validate_rack_nozzle_text(const std::string &text, double extruder_diameter);
// P5 (the filament menu's Rack nozzle size): the sizes 1-based `filament_id` can be pinned to, the distinct
// diameters in its extruder's rack, sorted; empty when that rack has fewer than two sizes.
std::vector<double> filament_rack_pin_choices(const ConfigBase &config, unsigned int filament_id);
// filament_rack_nozzle_diameter with 0-based `filament` pinned to `diameter` (0 = its extruder's nozzle), sized for
// `filaments`; { 0 } (the unused value) when nothing is pinned.
std::vector<double> set_filament_rack_pin(std::vector<double> pins, size_t filament, size_t filaments, double diameter);
// Mixed (virtual) filaments have no nozzle of their own: their passes print with their component filaments. The
// filament whose nozzle a 1-based `filament_id` resolves to: itself for a physical filament, and for a mixed filament
// (an id past the physical ones, mixed_filament_definitions) the component that prints through the finest nozzle
// (its pin / rack slot / filament_map decide which; components of one diameter all give the same answer). Every
// per-filament nozzle lookup below (diameter, extruder, rack pin and slot, the per-nozzle process tool) goes through
// it, so a mixed filament reads its components' nozzle, not extruder 1's. Ids it cannot resolve are returned as given.
unsigned int nozzle_filament_of(const ConfigBase &config, unsigned int filament_id);
// The rack nozzle size filament `filament_id` (1-based) is pinned to, by its slot or by size, 0 when none. `config` has the
// printer's keys: neither has an effect on a printer without a rack (see filament_rack_size_in_effect()).
double filament_rack_pin(const ConfigBase &config, unsigned int filament_id);
// The nozzle diameter 1-based `filament_id` prints with, on any config: its physical extruder's
// (physical_extruder_for_filament), or the rack nozzle size it is pinned to when its extruder's rack has one.
// Equals nozzle_diameter[physical extruder] whenever no rack diameters are declared. (The PrintConfig overload is
// declared in PrintConfig.hpp.)
double nozzle_diameter_for_filament(const ConfigBase &config, unsigned int filament_id);
// The same on a given layer of a grouped print: the diameter of the nozzle the grouping put the filament on there,
// or the static answer when the grouping has no entry for it.
double nozzle_diameter_for_filament_on_layer(const PrintConfig &config, const MultiNozzleUtils::LayeredNozzleGroupResult *group,
                                             unsigned int filament_id, int layer_id);
// Nozzle groups of an extruder with declared rack diameters: one (diameter, volume type) group per kind of nozzle.
// Returns false (groups untouched) when the extruder declares none.
bool rack_nozzle_groups(const ConfigBase &config, size_t extruder, std::vector<std::pair<std::string, std::pair<NozzleVolumeType, int>>> &groups);
// The grouping's nozzle list (ToolOrdering's build_filament_group_context) from its nozzle groups (build_nozzle_groups). When
// some extruder declares a rack (rack text: extruder_rack_nozzle_override over extruder_rack_nozzle_diameter), the nozzles are
// listed by physical slot, as Bambu Studio 2.9.x does (build_nozzle_list_from_extruder_nozzles): an extruder's rack nozzles in
// rack order, any other extruder's nozzles as its groups give them, extruder 0 first. group_id == index == the global slot (H2C:
// left 0, right rack slots 1..6), which slice_info's <filament group_id> / <nozzle id>, the G-code header's filament_nozzle_map
// and the printer's get_auto_nozzle_mapping request all carry; the printer checks the hotend in that slot. Without a rack the
// sorted build_nozzle_list order as before. A rack of one kind of nozzle numbers the same either way.
std::vector<MultiNozzleUtils::NozzleInfo> grouping_nozzle_list(const ConfigBase &config, const std::vector<MultiNozzleUtils::NozzleGroupInfo> &nozzle_groups);
// Makes a filament -> nozzle map (0-based nozzle ids into `nozzle_list`) honour the rack sizes: a used filament on a
// nozzle of another diameter than nozzle_diameter_for_filament() moves to a nozzle of its extruder with that
// diameter (one its thickness fits, see nozzle_type_fits_filament, then the same volume type when there is one).
// A filament pinned to a size (filament_rack_pin) moves to a nozzle of that size no other used filament is on, when there is one (rule S, owner 2026-11-22: two filaments pinned to the
// 0.6 shared one 0.6 and flushed into each other while a second 0.6 stood unused); only when every nozzle of that size
// is taken does it share the first. A size-pinned filament the grouping put on a nozzle of its size stays there, unless a
// lower-numbered size-pinned filament stays on it too and a free one exists. Slot pins keep their slot. Returns the number
// of filaments moved.
int pin_rack_nozzle_diameters(const PrintConfig &config, const std::vector<MultiNozzleUtils::NozzleInfo> &nozzle_list,
                              const std::vector<unsigned int> &used_filaments, std::vector<int> &filament_nozzle_map);
// Per layer, whether every filament prints on a nozzle of the diameter it was sliced for and of a type its thickness fits
// (nozzle_type_fits_filament). Empty when it does, else a message naming the first filament, layer and diameters that
// do not match. With `full_config` (the print's full config) also what grouped_extruder_mismatch() finds (NozzleProcess.hpp).
std::string check_rack_nozzle_diameters(const PrintConfig &config, const MultiNozzleUtils::LayeredNozzleGroupResult &group,
                                        const ConfigBase *full_config = nullptr);
// Whether the grouping puts the plate's filaments on two or more different nozzle diameters of ONE extruder's rack, on a
// two-extruder rack machine (H2C: nozzle_diameter.size() == 2 and extruder_max_nozzle_count > 1). H2C firmware refuses an
// in-job swap between rack hotends of different diameters ("Hotend type mismatch detected during printing"). A single-extruder
// rack (H3C), a machine without a rack and a plate with one diameter per extruder give false.
bool rack_group_mixes_nozzle_diameters(const PrintConfig &config, const MultiNozzleUtils::LayeredNozzleGroupResult &group);
// Rule P (owner 2026-11-22): on an automatic filament map of a two-extruder machine with a nozzle rack (H2C) the grouping
// decides the extruder, so a rack pin is honoured there, not read from the saved filament_map. Whether that applies to
// `config`. A hand-set map (hand_set_filament_map) never.
bool rack_pins_follow_grouping(const ConfigBase &config);
// R3: whether filament_map_mode is a map set by hand: Manual or Nozzle Manual (or no key). Auto For Flush / Match / Quality are
// grouped by the engine.
bool hand_set_filament_map(const ConfigBase &config);
// Whether a used (0-based) filament carries a rack size or slot pin.
bool has_used_rack_pins(const ConfigBase &config, const std::vector<unsigned int> &used_filaments);
// The extruders (0-based, one flag per extruder) that can take 1-based `filament_id`'s rack pin; empty when it has none.
// A size pin: every extruder with a nozzle of that size (its rack, or its own nozzle when it has no rack). A slot pin k:
// the lowest extruder that shows k rack slots (a slot belongs to one extruder).
std::vector<bool> rack_pin_extruders(const ConfigBase &config, unsigned int filament_id);
// The extruder 1-based `filament_id` prints its rack pin on when the filament map puts it on `map_extruder`: that one,
// except under rack_pins_follow_grouping() when the filament is pinned: then the lowest extruder that can take the pin
// (R2: the saved map plays no part), or `map_extruder` when none can. With an automatic map decided before the cut
// (automatic_map_before_cut) `map_extruder` stays when it can take the pin: that is where the filament prints.
size_t rack_pin_extruder(const ConfigBase &config, unsigned int filament_id, size_t map_extruder);
// Rules P and P2, before the automatic grouping: bars each used (0-based) pinned filament from the extruders that cannot take
// its pin (adds it to `unprintable[extruder]`); then, on an extruder its FORCED pins (one extruder can take them) put on
// exactly one size, bars every other used filament that would print there with another size, unless that leaves it no
// extruder. Returns a message when some pinned filament is left no extruder, else empty. Does nothing unless
// rack_pins_follow_grouping().
std::string bar_rack_pin_extruders(const ConfigBase &config, const std::vector<unsigned int> &used_filaments,
                                   std::vector<std::set<int>> &unprintable);
// R1: `map` (1-based extruder per filament, a plate grouped on its own map: print by object) with every used (0-based)
// filament that the pin rules bar from its extruder moved to the lowest extruder they leave it. P2 moves none to an extruder
// that does not reach what it prints (`out_of_reach`, 0-based filaments per extruder). `map` unchanged unless
// rack_pins_follow_grouping() and a used filament is pinned.
std::vector<int> rack_pin_filament_map(const ConfigBase &config, const std::vector<unsigned int> &used_filaments, std::vector<int> map,
                                       const std::vector<std::set<int>> &out_of_reach = {});
// The nozzle size every used (0-based) filament prints with that `map` (1-based) puts on `extruder`: its pin's, else the
// extruder's own. Empty for an extruder without a rack.
std::map<unsigned int, double> rack_sizes_on_extruder(const ConfigBase &config, const std::vector<unsigned int> &used_filaments,
                                                      const std::vector<int> &map, size_t extruder);
// Rule P2 broken by `map`: `filament` prints on `extruder` with `size`, although `pinned` can only print there with
// `pinned_size` (0-based filaments). Something, as a rule the nozzles' reach, keeps the filament off the other extruder.
struct RackPinConflict
{
    unsigned int filament;
    size_t       extruder;
    double       size;
    unsigned int pinned;
    double       pinned_size;
};
std::vector<RackPinConflict> rack_pin_conflicts(const ConfigBase &config, const std::vector<unsigned int> &used_filaments,
                                                const std::vector<int> &map);
// Whether 0-based `filament`, printing on `extruder`, has a rack pin that no other extruder can take.
bool tied_to_rack_nozzle(const ConfigBase &config, unsigned int filament, size_t extruder);
// Configuration errors of the rack keys (an extruder's nozzle_diameter missing from its rack, a pin no rack nozzle
// has, a slot pin past the end of the rack), or empty.
std::string validate_rack_nozzle_diameters(const PrintConfig &config, const std::vector<unsigned int> &used_filaments);
// Whether a problem with setting `opt_key` is put right in the Extruder settings window: the rack keys, which no settings tab shows.
bool is_extruder_settings_key(const std::string &opt_key);
// Whether the printer can carry a TPU285 nozzle (2.85 mm filament): its variant lists offer the type (H3C, P3C), or its rack
// holds one.
bool printer_has_tpu285_path(const ConfigBase &config);
// Whether a nozzle of `type` takes the thickness of 1-based `filament_id`: on a printer with the TPU285 path a 2.85 mm filament
// prints only on a TPU285 nozzle and a 1.75 mm one never does. Always true on any other printer.
bool nozzle_type_fits_filament(const ConfigBase &config, NozzleVolumeType type, unsigned int filament_id);
// Whether `rack` holds a nozzle of `diameter` that takes the thickness of 1-based `filament_id`.
bool rack_size_fits_filament(const ConfigBase &config, const std::vector<RackNozzle> &rack, double diameter, unsigned int filament_id);
// Bambu Studio 2.9.1: on a printer with the TPU285 path, every used filament needs a nozzle its thickness fits among those it
// can print on: the rack slot it is set to, else its extruder's nozzles of the size it is sliced for.
// "The <type> nozzle can not print <filament>." or empty. Part of validate_rack_nozzle_diameters.
std::string validate_tpu285_nozzles(const PrintConfig &config, const std::vector<unsigned int> &used_filaments);

// ---- P9: rack slots as tools (H2C) -------------------------------------------------------------------------------
//
// A rack slot is one entry of an extruder's rack text (extruder_rack_nozzle_diameter, or the project's
// extruder_rack_nozzle_override over it), counted from 1. An extruder whose rack lists two or more nozzles shows its
// slots as tools of their own on the Process tab (each with its own size and process profile). A filament can be pinned
// to a slot (filament_rack_nozzle_slot): it then prints with that slot's size and on that slot's nozzle of the
// grouping, so a change to a filament on another slot of the same extruder is a rack nozzle change (M632 / M633).
// Slot k of an extruder is its k-th rack position: the grouping numbers its nozzles by physical slot (grouping_nozzle_list), so
// the job's nozzle ids name the rack positions the printer checks.

// Whether extruder `extruder` has a nozzle rack (extruder_max_nozzle_count > 1; a config without that key: any).
bool extruder_has_nozzle_rack(const ConfigBase &config, size_t extruder);
// The number of rack slots extruder `extruder` shows: its rack's nozzle count when it has a nozzle rack and the rack lists two
// or more nozzles, else 0.
size_t rack_slot_count(const ConfigBase &config, size_t extruder);
// "Right 0.6" on Bambu's two-extruder machines, "T2 0.6" elsewhere: an extruder's rack nozzles of one size.
std::string rack_size_name(const ConfigBase &config, size_t extruder, double diameter);
// "5 x 0.4, 1 x 0.6": a rack by size, in rack order.
std::string rack_summary(const std::vector<RackNozzle> &rack);
// "Right slot 3" on Bambu's two-extruder machines, "T2 slot 3" elsewhere (1-based slot).
std::string rack_slot_name(const ConfigBase &config, size_t extruder, int slot);
// Whether any extruder of the printer has a nozzle rack (H2C, H3C, P3C), set up or not. A config without
// extruder_max_nozzle_count has one when it lists rack nozzles.
bool printer_has_nozzle_rack(const ConfigBase &printer);
// The slot the project keeps for 1-based `filament_id` (filament_rack_nozzle_slot), 0 when none. Only for what stores or
// remembers the choice: a printer without a rack keeps it for the way back to one that has a rack, and prints without it.
int  saved_filament_rack_slot(const ConfigBase &project, unsigned int filament_id);
bool has_saved_filament_rack_slots(const ConfigBase &project);
// The slot 1-based `filament_id` really prints on, 0 when none: the saved one on a printer with a nozzle rack, none on any other
// (owner report 2026-12-30: a slot chosen on an H2C stopped the slice on an H2D). Everything that slices, sends or shows
// the slot asks this. A slot past the end of the rack, or of a rack that is not set up, is in effect: the slice is refused.
int  filament_rack_slot_in_effect(const ConfigBase &config, unsigned int filament_id);
int  filament_rack_slot_in_effect(const ConfigBase &printer, const ConfigBase &project, unsigned int filament_id);
bool has_filament_rack_slots_in_effect(const ConfigBase &config);
// The same for the size (filament_rack_nozzle_diameter, "Rack nozzle size"): a size chosen on an H2C stopped the slice on an H2D.
// A printer takes sizes when it has a nozzle rack, or when its own preset lists rack nozzles (extruder_rack_nozzle_diameter).
bool   printer_takes_rack_sizes(const ConfigBase &printer);
double saved_filament_rack_size(const ConfigBase &project, unsigned int filament_id);
bool   has_saved_filament_rack_sizes(const ConfigBase &project);
double filament_rack_size_in_effect(const ConfigBase &config, unsigned int filament_id);
double filament_rack_size_in_effect(const ConfigBase &printer, const ConfigBase &project, unsigned int filament_id);
// A two-extruder machine's plates as set by hand: the sides (1-based) and the used filaments (0-based).
struct PlateSides
{
    std::vector<int> map;
    std::vector<int> used;
};
// Per filament, 1 when the project keeps a rack slot or a rack size for it, else 0.
std::vector<int> saved_filament_rack_choices(const ConfigBase &project);
// The filaments (0-based) whose saved rack slot or size (`saved`, > 0) is given up: put on the left, where no rack is, and on the
// right nowhere. The side menu forgets the slot and size of a filament set to Left in the same way.
std::vector<unsigned int> rack_choices_given_up(const std::vector<int> &saved, const std::vector<PlateSides> &plates);
// filament_rack_nozzle_slot with 0-based `filament` pinned to `slot` (0 = none), sized for `filaments`; { 0 } when nothing
// is pinned.
std::vector<int> store_filament_rack_slot(std::vector<int> pins, size_t filament, size_t filaments, int slot);
// Bambu's two-extruder machines (owner hand test 2026-11-02): filament_side_pin with 0-based `filament` pinned to `side`
// (0 = auto, 1 = left, 2 = right), sized for `filaments`; { 0 } when nothing is pinned. Other filaments' pins are kept.
std::vector<int> set_filament_side_pin(std::vector<int> pins, size_t filament, size_t filaments, int side);
// The plate's manual filament map for the pins: each pinned filament on its side, every other one where the grouping put it
// (`auto_map`, 1-based sides; left when unknown). Empty when nothing is pinned (the plate goes back to automatic grouping).
std::vector<int> manual_filament_map_from_pins(const std::vector<int> &pins, const std::vector<int> &auto_map, size_t filaments);
// Which side 0-based `filament` prints on, as far as it was set by hand before a slice: its own pin (filament_side_pin), else
// the plate's manual map (`plate_map`, empty on an automatic plate). 1 = left, 2 = right, 0 = neither says: the grouping decides.
int hand_set_filament_side(const std::vector<int> &pins, const std::vector<int> &plate_map, size_t filament);
// The whole map (1-based sides) a plate's sides were set by hand to: hand_set_filament_side(), and for a filament without one
// the project's saved map, else the left. Empty when nothing was set by hand (automatic grouping).
std::vector<int> filament_map_from_hand_set_sides(const std::vector<int> &pins, const std::vector<int> &plate_map,
                                                  const std::vector<int> &project_map, size_t filaments);
// The slot whose process 1-based `filament_id` prints with: its pin, else the first slot of its extruder's rack with the size
// it prints with (two slots of one size print alike). 0 when its extruder shows no slots or no slot has that size.
int filament_rack_slot(const ConfigBase &config, unsigned int filament_id);
// The index into `nozzle_list` (the grouping's nozzles) of extruder `extruder`'s rack slot `slot`, -1 when there is none. On a
// list in physical slot order (grouping_nozzle_list) that is the slot's own nozzle; on a list sorted by kind (build_nozzle_list)
// the n-th nozzle of the slot's kind.
int rack_slot_nozzle_index(const ConfigBase &config, const std::vector<MultiNozzleUtils::NozzleInfo> &nozzle_list, size_t extruder, int slot);

// H3C slot process groups (owner 2026-11-14): on a single extruder with a nozzle rack (H3C), the rack slots that are tools of
// their own on the Process tab (id "T1.<slot>"), sorted: every slot a filament is pinned to (filament_rack_nozzle_slot) and
// every slot whose nozzle type differs from the extruder's (the TPU285 slot). The other slots stay in their size group ("T1",
// "T1:0.6"). Empty on any other printer (the H2C keeps its size groups as before).
std::vector<int> split_rack_slots(const ConfigBase &config, size_t extruder);
// The split rack slot (1-based) 1-based `filament_id` prints with, 0 when none: its pin when that slot is split, else (unpinned)
// the first split slot that nobody is pinned to whose type the filament needs (a 2.85 mm filament: TPU285; a High Flow
// filament: High Flow).
int filament_split_rack_slot(const ConfigBase &config, unsigned int filament_id);

// Send-time check (the printer's reported rack).
struct RackSlotUse
{
    size_t                    extruder{ 0 };
    int                       slot{ 0 };      // 1-based
    double                    diameter{ 0. };
    bool                      pinned{ false }; // some filament is pinned to it (it needs a nozzle of its own)
    std::vector<unsigned int> filaments;       // 0-based
};
// The rack slots the used filaments (0-based) print with, sorted by extruder and slot.
std::vector<RackSlotUse> rack_slots_in_use(const ConfigBase &config, const std::vector<unsigned int> &used_filaments);
// What the printer cannot print of `uses`, one message per size, naming the slots: `available` holds, per logical extruder,
// the sizes of every usable nozzle it reports (mounted and rack; empty = not reported, never a problem). A pinned slot
// needs a nozzle of its own; unpinned filaments of one size share one.
std::vector<std::string> rack_slot_send_problems(const ConfigBase &config, const std::vector<RackSlotUse> &uses,
                                                 const std::vector<std::vector<double>> &available);
// "Sync from printer": the project's rack texts (extruder_rack_nozzle_override) from the reported nozzles, per logical
// extruder the mounted nozzle first and then the rack positions in order. An extruder that reports fewer than two nozzles
// keeps its `current` text; an all-empty result is returned empty.
std::vector<std::string> rack_override_from_reported(const std::vector<std::vector<double>> &mounted_then_rack, const std::vector<std::string> &current);
// The same with each nozzle's type (owner bug 2026-11-07, H3C: size AND type per slot). `extruder_types` is the project's
// nozzle_volume_type per extruder: a slot without ":<type>" takes it (extruder_rack_nozzles), so a slot of that type is written
// bare and every other slot names its type. `capacity` (extruder_max_nozzle_count per extruder; missing = no limit) caps an
// extruder's slots, and an extruder of capacity 1 (no rack) keeps its `current` text.
std::vector<std::string> rack_override_from_reported(const std::vector<std::vector<RackNozzle>> &mounted_then_rack,
                                                     const std::vector<std::string> &current, const std::vector<int> &extruder_types,
                                                     const std::vector<int> &capacity);

// ---- 4. Per-nozzle filament values ------------------------------------------------------------------------------

struct FilamentNozzleVariant
{
    int                                              tool{0};       // 1-based, 0 = any
    int                                              flow_mode{-1}; // -1 = any
    double                                           diameter{0.};  // 0 = any
    std::vector<std::pair<std::string, std::string>> values;
};

// Parses one filament's filament_nozzle_variants. Problems (an entry without a selector, a value without "=") go
// to `errors` and the entry or pair is skipped.
std::vector<FilamentNozzleVariant> parse_filament_nozzle_variants(const std::string &text, std::vector<std::string> *errors = nullptr);
// The keys an entry may set: the filament preset's vector options other than identity ones (the preset's names,
// colour, type, the variants key itself).
bool is_filament_nozzle_variant_key(const std::string &key);
// Writes each filament's matching entries over its own values in a full print config, the less specific first
// (any < flow < diameter < diameter + flow < tool). Flow-variant keys packed per filament
// (filament_flow_step_size) get the value in each of the filament's flow slots, or only in the slot of the entry's
// flow type. Returns the number of values written; `errors` gets the keys that could not be set.
int resolve_filament_nozzle_variants(DynamicPrintConfig &config, std::vector<std::string> *errors = nullptr);

// ---- 4b. Editing per-nozzle filament values (P5: the Filament tab's nozzle-size switch and table) ---------------
//
// The stored key and its text format stay as P4 made them (CLI and older presets): the editor reads the text with
// parse_filament_nozzle_variants() and writes it back with format_filament_nozzle_variants().

// "0.6", "0.25": a nozzle diameter as a selector word.
std::string format_nozzle_diameter_word(double diameter);
// One entry's selector: "T2 0.6 high_flow" (the tool 1-based, as stored), words left out when "any".
std::string format_filament_nozzle_selector(int tool, double diameter, int flow_mode);
// The text of `variants`: "<selector>: key=value, key=value | ...". Entries without values are left out.
std::string format_filament_nozzle_variants(const std::vector<FilamentNozzleVariant> &variants);
// The keys the Filament tab's nozzle-size switch edits: a per-nozzle filament value (is_filament_nozzle_variant_key)
// held as numbers, percentages, switches or a choice (text values could not be written in the format), and not one
// that belongs to the spool or the bed rather than the nozzle (cost, density, bed plate temperatures...).
bool is_filament_nozzle_size_key(const std::string &key);
// Why `value` cannot be stored for `key` in filament_nozzle_variants, or empty when it can.
std::string validate_filament_nozzle_value(const std::string &key, const std::string &value);
// Every problem of a filament_nozzle_variants text: the parser's, keys that are not filament values, values that
// are not values of their key, and characters the format cannot hold. Empty when the text is valid.
std::vector<std::string> validate_filament_nozzle_variants(const std::string &text);
// The value an entry with exactly this selector (tool, diameter, flow mode) sets for `key`; false when none does.
bool find_filament_nozzle_value(const std::string &text, int tool, double diameter, int flow_mode, const std::string &key,
                                std::string *value = nullptr);
// The text with the entry of exactly this selector setting `key` to `value` (created when missing); an empty
// `value` removes the key from that entry (and the entry when it has no value left). Other entries keep their order.
std::string set_filament_nozzle_value(const std::string &text, int tool, double diameter, int flow_mode, const std::string &key,
                                      const std::string &value);
// The nozzle diameters the text names, sorted, each once.
std::vector<double> filament_nozzle_variant_diameters(const std::string &text);
// The Filament tab's view of one filament preset (`filament`, its own config) on a `diameter` nozzle: the entries
// for any tool whose diameter is `diameter` or any, over the preset's own values, the less specific first. Values
// kept per flow mode (filament_flow_support) take a flow entry in that mode's slot only; other values take it when
// `flow_mode` (the mode the tab shows, -1 = both) is the entry's. Returns the number of values written.
int apply_filament_nozzle_size_view(DynamicPrintConfig &filament, double diameter, int flow_mode);

// ---- 5. physical_nozzle_properties ------------------------------------------------------------------------------

// "0.4-standard,0.6-high_flow,..." : every physical nozzle (an extruder's rack nozzles one by one) with its
// diameter and flow type.
std::string physical_nozzle_properties(const ConfigBase &config);
// Whether the G-code declares them: the printer asks for it (support_filament_nozzle_mapping), or it has two or more
// nozzles of different diameters (mixed heads or a mixed rack).
bool emit_physical_nozzle_properties(const ConfigBase &config);

// ---- 7. The G-code's tool numbers -------------------------------------------------------------------------------

// The tool (0-based) the G-code names for each filament (index filament - 1) when filament_nozzle_assignment moves
// filaments to other tools of a toolchanger: each filament's assigned tool, the filaments the print does not use
// spread over the tools left free so the map is one-to-one. Empty - the G-code names each filament's own tool, as
// before - when nothing is assigned, the result would be the identity, the printer is not a toolchanger with one
// tool per filament, or two used filaments share a tool (`shared`, when given, is then set).
std::vector<int> filament_output_tools(const PrintConfig &config, const std::vector<unsigned int> &used_filaments, bool *shared = nullptr);
// The inverse: for each tool the filament (0-based) it prints, from a filament -> tool map.
std::vector<int> output_tool_filaments(const std::vector<int> &filament_tools);
// Writes into `out` the per-filament values of `source` in tool space: entry t of each per-filament vector is the value
// of the filament printed on tool t (a tool no filament prints takes filament 1's). The filament options, the
// project's per-filament keys (colour, flow type...) and the G-code's temperature aliases are rewritten; a value
// packed per flow type (filament_flow_step_size) is first resolved to the filament's own flow type, and the packing
// keys follow. Values of `out` win over `source` as the source of a key (the placeholder parser's own overrides).
// filament_nozzle_assignment becomes empty: in tool space every filament is on its own tool.
void filament_values_to_tool_space(DynamicConfig &out, const ConfigBase &source, const std::vector<int> &filament_tools);

} // namespace Slic3r

#endif // slic3r_ToolSlots_hpp_
