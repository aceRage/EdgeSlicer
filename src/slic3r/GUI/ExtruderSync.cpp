#include "ExtruderSync.hpp"

#include <algorithm>
#include <memory>

#include "libslic3r/Config.hpp"
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r {
namespace GUI {

namespace {

// The settings of an extruder page that describe its hardware, which no other extruder takes.
bool is_hardware_key(const std::string &key)
{
    return key == "nozzle_diameter" || key == "extruder_offset" || key == "tool_part_fan_name";
}

const ConfigOptionVectorBase *vector_option(const DynamicPrintConfig &config, const std::string &key)
{
    return dynamic_cast<const ConfigOptionVectorBase *>(config.option(key));
}

// Whether the preset keeps one value of the setting per extruder and nozzle variant, not one per extruder.
bool is_kept_per_variant(const DynamicPrintConfig &config, const std::vector<size_t> &variant_sources, const std::string &key)
{
    const auto *ids = config.option<ConfigOptionInts>("printer_extruder_id");
    const auto *opt = vector_option(config, key);
    return !variant_sources.empty() && is_printer_extruder_variant_option(key) && ids != nullptr && opt != nullptr &&
           opt->size() == ids->size();
}

} // namespace

ExtruderSyncPlan plan_extruder_sync(const DynamicPrintConfig &edited, const DynamicPrintConfig &saved,
                                    const std::vector<size_t> &variant_sources, const std::vector<int> &flow_types,
                                    size_t source_extruder, const std::vector<std::string> &keys)
{
    ExtruderSyncPlan plan;
    const auto      *nozzles = vector_option(edited, "nozzle_diameter");
    const size_t     count   = nozzles == nullptr ? 0 : nozzles->size();
    if (count < 2 || source_extruder >= count)
        return plan;

    const std::vector<int> drives = resolved_extruder_types(edited, count);
    auto flow_type = [&flow_types](size_t e) { return e < flow_types.size() ? flow_types[e] : int(nvtStandard); };
    // Orca's rule for a value kept per variant: the same drive and nozzle flow type, or a Hybrid nozzle.
    auto takes_variant = [&](size_t e) {
        return drives[e] == drives[source_extruder] && (flow_type(e) == flow_type(source_extruder) || flow_type(e) == int(nvtHybrid));
    };

    for (const std::string &key : keys) {
        const auto *opt = vector_option(edited, key);
        if (opt == nullptr || is_hardware_key(key))
            continue;
        const std::vector<std::string> values = opt->vserialize();
        const size_t from = printer_extruder_variant_value_index(edited, variant_sources, key, source_extruder);
        if (from >= values.size())
            continue;

        const bool      per_variant = is_kept_per_variant(edited, variant_sources, key);
        ExtruderSyncRow row;
        row.key  = key;
        row.from = int(from);
        row.to.assign(count, -1);
        for (size_t e = 0; e < count; ++e) {
            const size_t to = printer_extruder_variant_value_index(edited, variant_sources, key, e);
            if (e == source_extruder || to >= values.size() || values[to] == values[from])
                continue;
            if (per_variant && !takes_variant(e))
                plan.withheld = true;
            else
                row.to[e] = int(to);
        }
        if (std::all_of(row.to.begin(), row.to.end(), [](int to) { return to < 0; }))
            continue;
        if (const auto *before = vector_option(saved, key); before != nullptr && from < before->size())
            row.modified = before->vserialize()[from] != values[from];
        plan.rows.push_back(std::move(row));
    }
    return plan;
}

void apply_extruder_sync(DynamicPrintConfig &config, const std::vector<ExtruderSyncCopy> &copies)
{
    for (const ExtruderSyncCopy &copy : copies) {
        auto *opt = dynamic_cast<ConfigOptionVectorBase *>(config.option(copy.key));
        if (opt == nullptr || copy.from < 0 || copy.to < 0 || size_t(copy.from) >= opt->size() || size_t(copy.to) >= opt->size())
            continue;
        const std::unique_ptr<ConfigOption> before(opt->clone());
        opt->set_at(before.get(), size_t(copy.to), size_t(copy.from));
    }
}

} // namespace GUI
} // namespace Slic3r
