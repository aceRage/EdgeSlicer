#include "ExtruderSync.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>

#include "libslic3r/Config.hpp"
#include "libslic3r/NozzleProcess.hpp"

namespace Slic3r {
namespace GUI {

namespace {

const std::set<std::string> &hardware_keys()
{
    static const std::set<std::string> keys {
        "nozzle_diameter",
        "nozzle_type",
        "nozzle_volume",
        "nozzle_volume_type",
        "default_nozzle_volume_type",
        "extruder_nozzle_volume_type",
        "extruder_printable_height",
        "extruder_printable_area",
        "extruder_bed_exclude_volumes",
        "extruder_offset",
        "extruder_rack_nozzle_diameter",
        "extruder_max_nozzle_count",
        "extruder_rack_nozzle_override",
        "nozzle_diameter_override",
        "ams_nozzle_idx",
        "handle_hotend_as_extruder",
        "tool_part_fan_name",
        "extruder_colour",
        "printer_extruder_id",
        "printer_extruder_variant",
        "extruder_variant_list",
        "extruder_type",
        "filament_nozzle_variants",
        "filament_flow_support",
        "process_flow_support",
        "printer_flow_support",
        "print_extruder_id",
        "print_extruder_variant",
        "process_extruder_values",
    };
    return keys;
}

std::string slot_text(const ConfigOptionVectorBase *opt, int index)
{
    if (opt == nullptr || opt->empty() || index < 0)
        return std::string();
    const std::vector<std::string> values = opt->vserialize();
    if (values.empty())
        return std::string();
    const size_t i = size_t(index) < values.size() ? size_t(index) : 0;
    return values[i];
}

bool slot_modified(const DynamicPrintConfig *edited, const DynamicPrintConfig *saved, const std::string &key, int index)
{
    if (edited == nullptr || saved == nullptr || index < 0)
        return false;
    const auto *now  = dynamic_cast<const ConfigOptionVectorBase *>(edited->option(key));
    const auto *then = dynamic_cast<const ConfigOptionVectorBase *>(saved->option(key));
    if (now == nullptr || then == nullptr || now->empty() || then->empty())
        return false;
    return slot_text(now, index) != slot_text(then, index);
}

int flow_slot(const DynamicPrintConfig &config, ConfigFlowDomain domain, const std::string &mode)
{
    const auto *support = config.option<ConfigOptionStrings>(flow_support_key(domain));
    if (support == nullptr || support->values.empty())
        return mode == FLOW_MODE_STANDARD ? 0 : -1;
    const auto it = std::find(support->values.begin(), support->values.end(), mode);
    return it == support->values.end() ? -1 : int(it - support->values.begin());
}

FilamentVolumeType mode_volume(const std::string &mode)
{
    return mode == FLOW_MODE_HIGH_FLOW ? fvtHighFlow : fvtStandard;
}

NozzleVolumeType extruder_volume(const DynamicPrintConfig *printer, size_t extruder)
{
    if (printer == nullptr)
        return nvtStandard;
    const auto *volumes = printer->option<ConfigOptionEnumsGeneric>("nozzle_volume_type");
    if (volumes == nullptr || volumes->values.empty())
        return nvtStandard;
    const size_t i = extruder < volumes->values.size() ? extruder : 0;
    return NozzleVolumeType(volumes->values[i]);
}

int extruder_drive(const DynamicPrintConfig *printer, size_t extruder)
{
    if (printer == nullptr)
        return int(etDirectDrive);
    size_t count = 1;
    if (const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(printer->option("nozzle_diameter")))
        count = std::max(count, nozzles->size());
    const std::vector<int> drives = resolved_extruder_types(*printer, count);
    if (extruder < drives.size())
        return drives[extruder];
    return drives.empty() ? int(etDirectDrive) : drives.front();
}

bool variant_target_ok(const DynamicPrintConfig *printer, int source, int target)
{
    if (source == target)
        return true;
    if (extruder_drive(printer, size_t(source)) != extruder_drive(printer, size_t(target)))
        return false;
    const NozzleVolumeType want = extruder_volume(printer, size_t(source));
    const NozzleVolumeType got  = extruder_volume(printer, size_t(target));
    return got == want || got == nvtHybrid;
}

size_t printer_extruder_count(const DynamicPrintConfig &config)
{
    const auto *nozzles = dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_diameter"));
    return nozzles == nullptr ? 0 : nozzles->size();
}

bool tick_scope(ExtruderSyncScope scope)
{
    // Filament variants and unsplit process / size slots differ on purpose, so none of those copies starts ticked.
    return scope == ExtruderSyncScope::PrinterExtruder || scope == ExtruderSyncScope::ProcessNozzle;
}

void add_row(ExtruderSyncPlan &plan, const ExtruderSyncRequest &request, const std::string &key,
             const std::vector<int> &indexes)
{
    if (request.edited == nullptr || is_extruder_sync_hardware_key(key))
        return;
    const auto *opt = dynamic_cast<const ConfigOptionVectorBase *>(request.edited->option(key));
    if (opt == nullptr || opt->empty())
        return;
    if (plan.source_column < 0 || size_t(plan.source_column) >= indexes.size())
        return;
    const int from = indexes[size_t(plan.source_column)];
    if (from < 0)
        return;

    ExtruderSyncRow row;
    row.key          = key;
    row.source_index = from;
    row.values.resize(indexes.size());
    row.target_indexes.assign(indexes.size(), -1);
    bool differs = false;
    for (size_t c = 0; c < indexes.size(); ++c) {
        row.values[c] = slot_text(opt, indexes[c]);
        if (int(c) == plan.source_column || indexes[c] < 0)
            continue;
        if (row.values[c] != row.values[size_t(plan.source_column)]) {
            row.target_indexes[c] = indexes[c];
            differs               = true;
        }
    }
    if (!differs)
        return;
    row.modified = slot_modified(request.edited, request.saved, key, from);
    row.initially_ticked = row.modified && tick_scope(plan.scope) && request.open_page_keys.count(key) > 0;
    plan.rows.push_back(std::move(row));
}

} // namespace

bool is_extruder_sync_hardware_key(const std::string &key)
{
    return hardware_keys().count(key) > 0;
}

ExtruderSyncPlan plan_extruder_sync(const ExtruderSyncRequest &request)
{
    ExtruderSyncPlan plan;
    if (request.edited == nullptr)
        return plan;

    if (request.type == Preset::TYPE_PRINTER) {
        plan.scope = ExtruderSyncScope::PrinterExtruder;
        const size_t count = printer_extruder_count(*request.edited);
        if (count < 2 || request.source_extruder < 0 || size_t(request.source_extruder) >= count)
            return plan;
        DynamicPrintConfig layout = *request.edited;
        if (request.printer != nullptr) {
            if (const ConfigOption *volumes = request.printer->option("nozzle_volume_type"))
                layout.set_key_value("nozzle_volume_type", volumes->clone());
        }
        const std::vector<size_t> sources = printer_extruder_variant_sources(layout);
        for (size_t e = 0; e < count; ++e) {
            ExtruderSyncColumn column;
            column.id    = int(e);
            column.title = "T" + std::to_string(e + 1);
            plan.columns.push_back(column);
        }
        plan.source_column = request.source_extruder;
        for (const std::string &key : request.keys) {
            std::vector<int> indexes(count, -1);
            for (size_t e = 0; e < count; ++e) {
                if (is_printer_extruder_variant_option(key) && int(e) != request.source_extruder &&
                    !variant_target_ok(request.printer != nullptr ? request.printer : request.edited, request.source_extruder, int(e)))
                    continue;
                indexes[e] = int(printer_extruder_variant_value_index(layout, sources, key, e));
            }
            add_row(plan, request, key, indexes);
        }
        return plan;
    }

    if (request.type == Preset::TYPE_FILAMENT) {
        plan.scope = ExtruderSyncScope::FilamentFlow;
        std::vector<std::string> modes = request.flow_modes;
        if (modes.empty()) {
            if (const auto *support = request.edited->option<ConfigOptionStrings>("filament_flow_support"))
                modes = support->values;
        }
        if (modes.size() < 2)
            return plan;
        int source = -1;
        for (size_t i = 0; i < modes.size(); ++i) {
            ExtruderSyncColumn column;
            column.id    = int(i);
            column.title = modes[i];
            plan.columns.push_back(column);
            if (modes[i] == request.source_flow_mode)
                source = int(i);
        }
        if (source < 0)
            return plan;
        plan.source_column = source;
        for (const std::string &key : request.keys) {
            if (!is_filament_flow_variant_option(key))
                continue;
            std::vector<int> indexes(modes.size(), -1);
            for (size_t i = 0; i < modes.size(); ++i)
                indexes[i] = flow_slot(*request.edited, ConfigFlowDomain::Filament, modes[i]);
            add_row(plan, request, key, indexes);
        }
        return plan;
    }

    if (request.type != Preset::TYPE_PRINT)
        return plan;

    if (request.process_split_nozzle) {
        plan.scope = ExtruderSyncScope::ProcessNozzle;
        size_t count = 0;
        if (request.printer != nullptr)
            count = printer_extruder_count(*request.printer);
        if (count < 2)
            return plan;
        for (size_t e = 0; e < count; ++e) {
            ExtruderSyncColumn column;
            column.id    = int(e);
            column.title = "T" + std::to_string(e + 1);
            plan.columns.push_back(column);
        }
        if (request.source_nozzle >= count)
            return plan;
        plan.source_column = int(request.source_nozzle);
        const FilamentVolumeType mode = mode_volume(request.source_flow_mode);
        for (const std::string &key : request.keys) {
            std::vector<int> indexes(count, -1);
            for (size_t e = 0; e < count; ++e)
                indexes[e] = process_nozzle_slot(*request.edited, key, e, mode);
            add_row(plan, request, key, indexes);
        }
        return plan;
    }

    if (request.process_split_size) {
        plan.scope = ExtruderSyncScope::ProcessSize;
        if (request.sizes.size() < 2)
            return plan;
        int source = -1;
        for (size_t i = 0; i < request.sizes.size(); ++i) {
            ExtruderSyncColumn column;
            column.id    = int(i);
            column.title = std::to_string(request.sizes[i]);
            plan.columns.push_back(column);
            if (std::fabs(request.sizes[i] - request.source_size) < 1e-6)
                source = int(i);
        }
        if (source < 0)
            return plan;
        plan.source_column = source;
        const FilamentVolumeType mode = mode_volume(request.source_flow_mode);
        for (const std::string &key : request.keys) {
            std::vector<int> indexes(request.sizes.size(), -1);
            for (size_t i = 0; i < request.sizes.size(); ++i)
                indexes[i] = process_diameter_slot(*request.edited, key, request.sizes[i], mode);
            add_row(plan, request, key, indexes);
        }
        return plan;
    }

    plan.scope = ExtruderSyncScope::ProcessFlow;
    std::vector<std::string> modes = request.flow_modes;
    if (modes.empty()) {
        if (const auto *support = request.edited->option<ConfigOptionStrings>("process_flow_support"))
            modes = support->values;
    }
    if (modes.size() < 2)
        return plan;
    int source = -1;
    for (size_t i = 0; i < modes.size(); ++i) {
        ExtruderSyncColumn column;
        column.id    = int(i);
        column.title = modes[i];
        plan.columns.push_back(column);
        if (modes[i] == request.source_flow_mode)
            source = int(i);
    }
    if (source < 0)
        return plan;
    plan.source_column = source;
    for (const std::string &key : request.keys) {
        if (!is_process_flow_variant_option(key))
            continue;
        std::vector<int> indexes(modes.size(), -1);
        for (size_t i = 0; i < modes.size(); ++i)
            indexes[i] = flow_slot(*request.edited, ConfigFlowDomain::Process, modes[i]);
        add_row(plan, request, key, indexes);
    }
    return plan;
}

std::vector<std::pair<std::string, int>> initially_ticked_selection(const ExtruderSyncPlan &plan)
{
    std::vector<std::pair<std::string, int>> selection;
    for (const ExtruderSyncRow &row : plan.rows) {
        if (!row.initially_ticked)
            continue;
        for (int index : row.target_indexes)
            if (index >= 0)
                selection.emplace_back(row.key, index);
    }
    return selection;
}

bool apply_extruder_sync(DynamicPrintConfig &config, const ExtruderSyncPlan &plan,
                         const std::vector<std::pair<std::string, int>> &selection)
{
    bool changed = false;
    for (const auto &item : selection) {
        const ExtruderSyncRow *row = nullptr;
        for (const ExtruderSyncRow &candidate : plan.rows)
            if (candidate.key == item.first) {
                row = &candidate;
                break;
            }
        if (row == nullptr || row->source_index < 0 || item.second < 0 || item.second == row->source_index)
            continue;
        if (is_extruder_sync_hardware_key(item.first))
            continue;
        auto *opt = dynamic_cast<ConfigOptionVectorBase *>(config.option(item.first));
        if (opt == nullptr || opt->empty())
            continue;
        if (size_t(row->source_index) >= opt->size() || size_t(item.second) >= opt->size())
            continue;
        std::unique_ptr<ConfigOption> before(opt->clone());
        opt->set_at(before.get(), size_t(item.second), size_t(row->source_index));
        if (slot_text(opt, item.second) != slot_text(dynamic_cast<const ConfigOptionVectorBase *>(before.get()), item.second))
            changed = true;
    }
    return changed;
}

} // namespace GUI
} // namespace Slic3r
