#pragma once

// The AMS mapping a Bambu print job carries, worked out ONCE for every sender: the desktop's send
// dialog (SelectMachineDialog), the phone's plate send and the phone's reprint of an archived job
// (RemoteSend). Before this file each of them had its own copy, and the phone's had drifted: it
// matched a two-extruder job against every AMS of the printer, where the dialog only offers a
// filament the AMS units feeding the extruder its G-code prints it with.
//
// Nothing here reads the plater or the presets: the caller says what the job is (its filaments,
// the filament -> extruder map it was sliced with, the printer profile's physical_extruder_map),
// so a job read back from a .gcode.3mf maps exactly like the plate that is on screen.

#include "libslic3r/ProjectTask.hpp" // FilamentInfo

#include <map>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {
class MachineObject;
namespace GUI {
namespace BambuSendMapping {

// SelectMachineDialog::do_ams_mapping's matching step. `filament_map` is the 1-based logical
// extruder per project filament as sliced (1 = left, 2 = right), empty for a one-extruder job:
// then every filament is matched against every AMS, as before. Otherwise each side's filaments are
// matched only against the AMS units that feed that side's physical extruder
// (BambuExtruderMap::logical_to_physical over `physical_extruder_map`), and the result is sorted by
// filament id. A side no AMS feeds is matched against that extruder's external spool holder
// instead (tray 254/255, MachineObject::ams_filament_mapping). Returns
// MachineObject::ams_filament_mapping's code (0 = mapped, 1 = order mapping on a printer without
// colour mapping, < 0 = nothing to map); the last non-zero side wins.
int auto_map(MachineObject* obj, const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map,
             const std::vector<int>& physical_extruder_map, std::vector<FilamentInfo>& result);

// A mapping entry that names a two-extruder printer's external spool holder: tray_id 254 / 255 and
// the same ams_id (slot_id "0"), as BambuStudio's mapping makes it.
bool is_external_spool(const FilamentInfo& f);

// The job's use_ams once its mapping is known (BambuStudio SelectMachineDialog::on_send_print):
// filaments from AMS slots and external spools -> true, from external spools only -> false. A
// mapping without an external spool returns `current` (the dialog's AMS setting), so every job
// that does not use an external spool sends exactly what it always did.
bool use_ams(const std::vector<FilamentInfo>& result, bool current);

// ---- A job sent without the AMS: the printer has none, or "Enable AMS" is off ----
//
// On a printer whose spool holders each feed their own nozzle such a job still needs a mapping: it
// says which holder every filament comes from. BambuStudio (do_ams_mapping, get_ams_mapping_result)
// maps it like any other job, against the holders only, and refuses to send one without a mapping.
// These printers are the two-extruder ones (holder 254 = left, 255 = right) and those with a nozzle
// rack on one toolhead (holders 255 down to 247, the H3C). Every other printer has one holder and
// needs no mapping.

// True when `obj` is such a printer and the job says enough to map it: on a two-extruder printer
// the extruder of every filament (`filament_map`, as for auto_map). False = send as before.
bool spool_holders_feed_nozzles(const MachineObject* obj, const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map);

// The mapping of such a job, one entry per filament in the order of `filaments`. On a two-extruder
// printer a filament can only come from the holder of the extruder it was sliced for, so it gets
// that one whatever the printer says is on it (holder_notices() tells when that looks wrong). With a
// nozzle rack several holders are possible: the filaments are matched by material and colour, as
// against AMS slots, and one that no holder fits keeps tray_id -1. Call it only when
// spool_holders_feed_nozzles() is true.
void map_to_spool_holders(MachineObject* obj, const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map,
                          const std::vector<int>& physical_extruder_map, std::vector<FilamentInfo>& result);

// use_ams of such a job, BambuStudio's rule: false without an AMS and for the holders 254 / 255, true
// for a nozzle rack's other holders while an AMS is attached.
bool spool_holders_use_ams(bool has_ams, const std::vector<FilamentInfo>& result);

// The material the printer says is on each spool holder (holder id -> "PLA"); a holder without an
// identified spool is left out.
std::map<int, std::string> spool_holder_types(const MachineObject* obj);

// What the person should know before such a job is sent (BambuStudio on_ok_btn). None of it stops the job.
struct HolderNotice
{
    enum Kind {
        SharedHolder,  // filaments of different colour or material on one holder: nothing changes the spool
        OtherMaterial, // the holder is set to another material than the filaments were sliced as
    };
    Kind             kind { SharedHolder };
    int              holder { -1 };  // the holder's id (254, 255, ...)
    std::vector<int> filaments;      // 0-based filament ids
    std::string      held_type;      // OtherMaterial: on the holder
    std::string      sliced_type;    // OtherMaterial: in the slice
};
std::vector<HolderNotice> holder_notices(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments,
                                         const std::map<int, std::string>& holder_types);

// SelectMachineDialog::filaments_mapped_to_wrong_extruder: the 0-based filament ids whose mapped
// tray sits in an AMS, or an external spool holder, that feeds another extruder than the sliced
// one. Unknown units are not judged. Empty for a one-extruder job.
std::vector<int> wrong_extruder(MachineObject* obj, const std::vector<FilamentInfo>& result, const std::vector<int>& filament_map,
                                const std::vector<int>& physical_extruder_map);

// What the three mapping strings need to know about the job besides the mapping itself.
struct ComposeInput
{
    // One entry per project filament (the arrays are that long, unused filaments included).
    size_t                   project_filament_count { 0 };
    // The filament preset id of each project filament ("GFA00"), "" when unknown.
    std::vector<std::string> filament_ids;
    // 1-based extruder per project filament, for "nozzleId"; empty on a one-nozzle printer, which
    // then gets no nozzleId at all (its payload stays exactly what it always was).
    std::vector<int>         nozzle_filament_map;
    // Units no entry may name (MachineObject::mapping_blocked_ams_ids: a rack AMS such as the H3C's
    // AMS 3H, and a nozzle rack's spool holders): such an entry goes out as "no tray".
    std::set<std::string>    blocked_ams_ids;
};

// SelectMachineDialog::get_ams_mapping_result: the v0 tray list, the v1 [{ams_id, slot_id}] list and
// the per-filament info PrintJob forwards. `filaments` are the job's filaments in the order the
// result was made from (the dialog's m_filaments). Returns false and leaves the strings alone when
// the result is empty or maps nothing; otherwise fills all three and returns whether every
// filament got a tray.
bool compose(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments, const ComposeInput& in,
             std::string& v0, std::string& v1, std::string& info);

// SelectMachineDialog::build_nozzles_info: [{id, type:null, flowSize, diameter}] for a two-nozzle
// printer (id 1 = left, 0 = right), "[]" for anything else. `volume_types` are NozzleVolumeType
// values per nozzle (missing = standard flow).
std::string nozzles_info(const std::vector<double>& diameters, const std::vector<int>& volume_types);

} // namespace BambuSendMapping
} // namespace GUI
} // namespace Slic3r
