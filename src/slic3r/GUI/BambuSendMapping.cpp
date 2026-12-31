#include "BambuSendMapping.hpp"

#include "AmsTypes.hpp"
#include "DeviceManager.hpp"
#include "SelectMachine.hpp" // CloudTaskNozzleId, FilamentMapNozzleId, get_nozzle_volume_type_cloud_string
#include "libslic3r/BambuExtruderMap.hpp"

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>

namespace Slic3r {
namespace GUI {
namespace BambuSendMapping {

using nlohmann::json;

bool is_external_spool(const FilamentInfo& f)
{
    return BambuExtruderMap::is_external_spool_ams_id(f.tray_id) && f.ams_id == std::to_string(f.tray_id);
}

bool use_ams(const std::vector<FilamentInfo>& result, bool current)
{
    bool has_ext = false, has_ams = false;
    for (const FilamentInfo& f : result) {
        if (f.tray_id < 0 || f.ams_id.empty())
            continue;
        if (is_external_spool(f))
            has_ext = true;
        else
            has_ams = true;
    }
    if (!has_ext)
        return current; // no external spool in the job: the send dialog's choice, as before
    return has_ams;     // BambuStudio: AMS and external -> true, external only -> false
}

int auto_map(MachineObject* obj,const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map,
             const std::vector<int>& physical_extruder_map, std::vector<FilamentInfo>& result)
{
    if (!obj)
        return -1;
    if (filament_map.empty()) {
        const int rc = obj->ams_filament_mapping(filaments, result);
        obj->strip_blocked_mapping(result); // never a rack AMS slot (H3C AMS 3H) yet
        return rc;
    }

    /* Two-extruder job: a filament can only be fed from an AMS connected to the extruder the
     * G-code prints it with, so map each side against its own AMS units, as BambuStudio's
     * do_ams_mapping does. Mapping every filament against every AMS let the 2026-09-23 H2C job
     * (sliced all on the right rack) send filament 10 from the left extruder's AMS HT; the
     * printer then re-arranged the filaments itself. */
    int                       rc = 0;
    std::vector<FilamentInfo> per_side[3]; // left, right, unknown
    for (const FilamentInfo& f : filaments) {
        const int logical = (f.id >= 0 && f.id < (int) filament_map.size()) ? filament_map[f.id] - 1 : -1;
        per_side[(logical == 0 || logical == 1) ? logical : 2].push_back(f);
    }
    result.clear();
    for (int side = 0; side < 3; ++side) {
        if (per_side[side].empty())
            continue;
        std::vector<FilamentInfo> side_result;
        const int only_physical = side < 2 ? BambuExtruderMap::logical_to_physical(physical_extruder_map, side) : -1;
        const int side_rc       = obj->ams_filament_mapping(per_side[side], side_result, std::vector<int>(), only_physical);
        if (side_rc != 0)
            rc = side_rc;
        result.insert(result.end(), side_result.begin(), side_result.end());
    }
    std::sort(result.begin(), result.end(), [](const FilamentInfo& a, const FilamentInfo& b) { return a.id < b.id; });
    obj->strip_blocked_mapping(result); // never a rack AMS slot (H3C AMS 3H) yet
    return rc;
}

// The logical extruder (0 = left, 1 = right) a filament was sliced for, -1 when the job does not say.
static int logical_extruder(const FilamentInfo& f, const std::vector<int>& filament_map)
{
    const int logical = (f.id >= 0 && f.id < (int) filament_map.size()) ? filament_map[f.id] - 1 : -1;
    return logical == 0 || logical == 1 ? logical : -1;
}

bool spool_holders_feed_nozzles(const MachineObject* obj, const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map)
{
    if (!obj || filaments.empty())
        return false;
    if (obj->is_multi_extruders())
        return std::all_of(filaments.begin(), filaments.end(),
                           [&filament_map](const FilamentInfo& f) { return logical_extruder(f, filament_map) >= 0; });
    return obj->is_rack_printer() && filament_map.empty();
}

void map_to_spool_holders(MachineObject* obj, const std::vector<FilamentInfo>& filaments, const std::vector<int>& filament_map,
                          const std::vector<int>& physical_extruder_map, std::vector<FilamentInfo>& result)
{
    result.clear();
    if (!spool_holders_feed_nozzles(obj, filaments, filament_map))
        return;
    if (!obj->is_multi_extruders()) {
        // A nozzle rack: the usual matching with every AMS left out, by asking for the units of an
        // extruder that does not exist. The holders a rack nozzle is fed from stay candidates.
        const int no_ams = 0xFF;
        obj->ams_filament_mapping(filaments, result, std::vector<int>(), no_ams);
        obj->strip_blocked_mapping(result);
        return;
    }
    for (const FilamentInfo& f : filaments) {
        const int    physical = BambuExtruderMap::logical_to_physical(physical_extruder_map, logical_extruder(f, filament_map));
        const int    holder   = BambuExtruderMap::external_spool_ams_id(physical);
        FilamentInfo r;
        if (!obj->external_spool_mapping_info(holder, r)) {
            // No identified spool on the holder ("?" on the Device page): what the job was sliced with.
            r         = f;
            r.tray_id = holder;
            r.ams_id  = std::to_string(holder);
            r.slot_id = "0";
            if (!r.color.empty() && r.color.front() == '#')
                r.color.erase(0, 1); // a spool's colour is "RRGGBBAA", a sliced filament's "#RRGGBBAA"
        }
        r.id       = f.id;
        r.distance = 0.f;
        result.push_back(r);
    }
}

bool spool_holders_use_ams(bool has_ams, const std::vector<FilamentInfo>& result)
{
    return has_ams && std::any_of(result.begin(), result.end(),
                                  [](const FilamentInfo& f) { return f.tray_id >= 0 && !f.ams_id.empty() && !is_external_spool(f); });
}

std::map<int, std::string> spool_holder_types(const MachineObject* obj)
{
    std::map<int, std::string> out;
    if (!obj)
        return out;
    for (AmsTray t : obj->is_rack_printer() ? obj->vir_slots : obj->external_spools())
        if (t.is_tray_info_ready())
            out[std::atoi(t.id.c_str())] = t.get_filament_type();
    return out;
}

std::vector<HolderNotice> holder_notices(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments,
                                         const std::map<int, std::string>& holder_types)
{
    std::map<int, std::vector<const FilamentInfo*>> by_holder; // holder -> the job's filaments on it
    for (const FilamentInfo& r : result) {
        if (r.tray_id < 0 || r.ams_id != std::to_string(r.tray_id) || !AmsTypes::is_rack_virtual_slot(r.tray_id))
            continue; // not a spool holder (their ids are 247..255, 254 / 255 included)
        for (const FilamentInfo& f : filaments)
            if (f.id == r.id)
                by_holder[r.tray_id].push_back(&f);
    }
    std::vector<HolderNotice> out;
    for (const auto& [holder, on_it] : by_holder) {
        HolderNotice shared;
        shared.holder = holder;
        bool differ   = false;
        for (const FilamentInfo* f : on_it) {
            shared.filaments.push_back(f->id);
            differ = differ || f->type != on_it.front()->type || f->color != on_it.front()->color;
        }
        if (differ)
            out.push_back(shared);

        const auto held = holder_types.find(holder);
        if (held == holder_types.end() || held->second.empty())
            continue;
        for (const FilamentInfo* f : on_it) {
            if (f->type == held->second)
                continue;
            HolderNotice n;
            n.kind        = HolderNotice::OtherMaterial;
            n.holder      = holder;
            n.filaments   = { f->id };
            n.held_type   = held->second;
            n.sliced_type = f->type;
            out.push_back(n);
        }
    }
    return out;
}

std::vector<int> wrong_extruder(MachineObject* obj, const std::vector<FilamentInfo>& result, const std::vector<int>& filament_map,
                                const std::vector<int>& physical_extruder_map)
{
    if (!obj || filament_map.empty())
        return {};
    std::vector<BambuExtruderMap::MappedTray> mapped;
    for (const FilamentInfo& f : result) {
        if (f.tray_id < 0 || f.ams_id.empty())
            continue;
        if (is_external_spool(f)) {
            // Each extruder has its own holder: Ext-R (255) feeds the right one only.
            mapped.push_back({ f.id, BambuExtruderMap::external_spool_physical_extruder(f.tray_id) });
            continue;
        }
        auto ams_it = obj->amsList.find(f.ams_id);
        if (ams_it == obj->amsList.end() || !ams_it->second)
            continue; // unknown unit: no AMS binding to check
        mapped.push_back({ f.id, ams_it->second->nozzle });
    }
    return BambuExtruderMap::filaments_on_wrong_extruder(filament_map, physical_extruder_map, mapped);
}

/* project_config "filament_map" numbers the nozzles 1 = left, 2 = right; the print task
 * numbers them 1 = left, 0 = right. Ported from BambuStudio SelectMachine.cpp. */
static int task_nozzle_id(int nozzle_id)
{
    if (nozzle_id == (int) FilamentMapNozzleId::NOZZLE_LEFT)
        return (int) CloudTaskNozzleId::NOZZLE_LEFT;
    if (nozzle_id == (int) FilamentMapNozzleId::NOZZLE_RIGHT)
        return (int) CloudTaskNozzleId::NOZZLE_RIGHT;
    /* unsupported nozzle id - pass it through rather than asserting in a send path */
    BOOST_LOG_TRIVIAL(error) << "convert_filament_map_nozzle_id, unexpected nozzle id " << nozzle_id;
    return nozzle_id;
}

static bool compose_checked(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments, const ComposeInput& in,
                            std::string& v0, std::string& v1, std::string& info);

bool compose(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments, const ComposeInput& in,
             std::string& v0, std::string& v1, std::string& info)
{
    if (result.empty())
        return false;
    // The last gate before the strings reach a printer: an entry naming a blocked unit (a rack AMS,
    // the H3C's AMS 3H, or a rack spool holder) goes out as "no tray", whatever chose it.
    std::vector<FilamentInfo> checked = result;
    for (FilamentInfo& r : checked)
        if (!r.ams_id.empty() && in.blocked_ams_ids.count(r.ams_id) != 0) {
            BOOST_LOG_TRIVIAL(warning) << "BambuSendMapping::compose: filament " << r.id << " was mapped to a slot that cannot be sent to yet, left unmapped";
            r.tray_id = -1;
            r.ams_id.clear();
            r.slot_id.clear();
        }
    return compose_checked(checked, filaments, in, v0, v1, info);
}

static bool compose_checked(const std::vector<FilamentInfo>& result, const std::vector<FilamentInfo>& filaments, const ComposeInput& in,
                            std::string& v0, std::string& v1, std::string& info)
{
    bool   valid   = true;
    size_t invalid = 0;
    for (const FilamentInfo& r : result)
        if (r.tray_id == -1) {
            valid = false;
            ++invalid;
        }
    if (invalid == result.size())
        return false;

    json j0 = json::array(), j1 = json::array(), ji = json::array();
    for (size_t i = 0; i < in.project_filament_count; ++i) {
        int  tray_id = -1;
        json item1;
        item1["ams_id"]  = 0xff;
        item1["slot_id"] = 0xff;
        json item;
        item["ams"]          = tray_id;
        item["targetColor"]  = "";
        item["filamentId"]   = "";
        item["filamentType"] = "";
        for (size_t k = 0; k < result.size(); ++k) {
            if (result[k].id != (int) i)
                continue;
            tray_id              = result[k].tray_id;
            item["ams"]          = tray_id;
            item["filamentType"] = k < filaments.size() ? filaments[k].type : result[k].type;
            if (i < in.filament_ids.size())
                item["filamentId"] = in.filament_ids[i];
            /* nozzle id */
            if (i < in.nozzle_filament_map.size())
                item["nozzleId"] = task_nozzle_id(in.nozzle_filament_map[i]);
            item["sourceColor"] = k < filaments.size() ? filaments[k].color : result[k].color;
            item["targetColor"] = result[k].color;
            /* An external spool holder is not an AMS tray: the v0 list carries -1 for it, while
             * ams_mapping_info keeps 254/255 and the v1 list names it {ams_id 254/255, slot_id 0}
             * (BambuStudio get_ams_mapping_result). */
            if (is_external_spool(result[k]))
                tray_id = -1;
            try {
                if (result[k].ams_id.empty() || result[k].slot_id.empty()) { // invalid case
                    item1["ams_id"]  = 255;
                    item1["slot_id"] = 255;
                } else {
                    item1["ams_id"]  = std::stoi(result[k].ams_id);
                    item1["slot_id"] = std::stoi(result[k].slot_id);
                }
            } catch (...) {}
        }
        j0.push_back(tray_id);
        j1.push_back(item1);
        ji.push_back(item);
    }
    v0   = j0.dump();
    v1   = j1.dump();
    info = ji.dump();
    return valid;
}

std::string nozzles_info(const std::vector<double>& diameters, const std::vector<int>& volume_types)
{
    json arr = json::array();
    /* only the two-nozzle machines carry nozzles info */
    if (diameters.size() != 2)
        return arr.dump();
    for (size_t i = 0; i < diameters.size(); ++i) {
        json n;
        n["id"]       = (int) (i == (size_t) ConfigNozzleIdx::NOZZLE_LEFT ? CloudTaskNozzleId::NOZZLE_LEFT : CloudTaskNozzleId::NOZZLE_RIGHT);
        n["type"]     = nullptr;
        n["flowSize"] = i < volume_types.size() ? get_nozzle_volume_type_cloud_string(volume_types[i]) : std::string("standard_flow");
        n["diameter"] = diameters[i];
        arr.push_back(n);
    }
    return arr.dump();
}

} // namespace BambuSendMapping
} // namespace GUI
} // namespace Slic3r
