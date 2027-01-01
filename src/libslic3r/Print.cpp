#include "AdaptiveLayerMerge.hpp"
#include "Config.hpp"
#include "Exception.hpp"
#include "LifecycleFire.hpp"
#include "Print.hpp"
#include "NozzleProcess.hpp"
#include "ToolSlots.hpp"
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include "BoundingBox.hpp"
#include "Brim.hpp"
#include "CostEstimate.hpp"
#include "BrimFilament.hpp"
#include "BrimSkirtReach.hpp"
#include "ClipperUtils.hpp"
#include "Extruder.hpp"
#include "Flow.hpp"
#include "Geometry/ConvexHull.hpp"
#include "I18N.hpp"
#include "LocalesUtils.hpp"
#include <set>
#include "LocalZOrderOptimizer.hpp"
#include "PrimeIntoModel.hpp"
#include "MixedSublayer.hpp"
#include "ParallelForFirstError.hpp"
#include "ShortestPath.hpp"
#include "Thread.hpp"
#include "Time.hpp"
#include "GCode.hpp"
#include "ConsistentLayerTime.hpp"
#include "ConsistentLayerTimeInfill.hpp"
#include "GCode/PostProcessor.hpp"
#include "GCode/WipeTower.hpp"
#include "GCode/WipeTower2.hpp"
#include "GCode/WipeTowerEstimate.hpp"
#include "GCode/MixedLayeringTower.hpp"
#include "GCode/SupportFilament.hpp"
#include "MixedFilamentCliGates.hpp"
#include "Geometry.hpp"
#include "Utils.hpp"
#include "PrintConfig.hpp"
#include "FilamentHotBedNozzleRules.hpp"
#include "Model.hpp"
#include "format.hpp"
#include <float.h>
#include <cmath>

#include <algorithm>
#include <iterator>
#include <limits>
#include <numeric>
#include <unordered_set>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/regex.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/nowide/cstdio.hpp>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>

//BBS: add json support
#include "nlohmann/json.hpp"

#include "GCode/ConflictChecker.hpp"
#include "GCode/ExtruderReachCheck.hpp"
#include "GCode/AdaptivePAProcessor.hpp"

#include <codecvt>

using namespace nlohmann;

// Mark string for localization and translate.
#define L(s) Slic3r::I18N::translate(s)

namespace Slic3r {

template class PrintState<PrintStep, psCount>;
template class PrintState<PrintObjectStep, posCount>;

namespace {
std::mutex                    s_slicing_pipeline_hook_mutex;
Print::SlicingPipelineHookFn  s_slicing_pipeline_hook_fn;
} // namespace

void Print::set_slicing_pipeline_hook_fn(SlicingPipelineHookFn fn)
{
    std::lock_guard<std::mutex> lock(s_slicing_pipeline_hook_mutex);
    s_slicing_pipeline_hook_fn = std::move(fn);
}

Print::SlicingPipelineHookFn Print::slicing_pipeline_hook_fn()
{
    std::lock_guard<std::mutex> lock(s_slicing_pipeline_hook_mutex);
    return s_slicing_pipeline_hook_fn;
}

PrintRegion::PrintRegion(const PrintRegionConfig &config) : PrintRegion(config, config.hash()) {}
PrintRegion::PrintRegion(PrintRegionConfig &&config) : PrintRegion(std::move(config), config.hash()) {}

size_t local_z_layer_id(const Layer &layer)
{
    return layer.id() - std::min(layer.id(), layer.object()->slicing_parameters().raft_layers());
}

bool local_z_interval_has_passes(const LocalZInterval &interval, const std::vector<SubLayerPlan> &plans)
{
    if (!interval.has_mixed_paint || interval.first_sublayer_idx >= plans.size())
        return false;
    if (interval.sublayer_count > 1)
        return true;
    const SubLayerPlan &first = plans[interval.first_sublayer_idx];
    return interval.sublayer_count == 1 && first.ratio_pass && first.split_interval;
}

unsigned int local_z_ratio_last_extruder(const std::vector<LocalZInterval> &intervals, const std::vector<SubLayerPlan> &plans,
                                         size_t row_idx, double print_z)
{
    for (const LocalZInterval &interval : intervals) {
        if (std::abs(interval.z_hi - print_z) > 1e-4 || !local_z_interval_has_passes(interval, plans))
            continue;
        const size_t end_idx = std::min(plans.size(), interval.first_sublayer_idx + interval.sublayer_count);
        for (size_t plan_idx = interval.first_sublayer_idx; plan_idx < end_idx; ++plan_idx) {
            const SubLayerPlan &plan = plans[plan_idx];
            if (!plan.ratio_pass || !plan.ratio_last_pass || plan.dependency_group != row_idx + 1)
                continue;
            for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e)
                if (!plan.painted_masks_by_extruder[e].empty())
                    return unsigned(e + 1);
        }
    }
    return 0;
}

unsigned int local_z_ratio_single_extruder(const std::vector<LocalZInterval> &intervals, const std::vector<SubLayerPlan> &plans,
                                           size_t row_idx, double print_z)
{
    for (const LocalZInterval &interval : intervals) {
        if (std::abs(interval.z_hi - print_z) > 1e-4 || !local_z_interval_has_passes(interval, plans))
            continue;
        unsigned int only     = 0;
        bool         any_pass = false;
        const size_t end_idx  = std::min(plans.size(), interval.first_sublayer_idx + interval.sublayer_count);
        for (size_t plan_idx = interval.first_sublayer_idx; plan_idx < end_idx; ++plan_idx) {
            const SubLayerPlan &plan = plans[plan_idx];
            if (!plan.ratio_pass || plan.dependency_group != row_idx + 1)
                continue;
            any_pass = true;
            for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e) {
                if (plan.painted_masks_by_extruder[e].empty())
                    continue;
                if (only != 0 && only != unsigned(e + 1))
                    return 0; // two filaments on this layer: keep the ordinary resolve
                only = unsigned(e + 1);
            }
        }
        if (any_pass)
            return only;
    }
    return 0;
}

namespace {

constexpr double LOCAL_Z_PERIMETER_MASK_EXPAND_MM = 0.10;

struct LocalZWipeTowerToolchange
{
    unsigned int old_tool { 0 };
    unsigned int new_tool { 0 };
};

struct LocalZWipeTowerPassRef
{
    size_t                    layer_to_print_idx { 0 };
    const SubLayerPlan       *plan { nullptr };
    std::vector<unsigned int> extruders;
};

static inline ExPolygons local_z_compensate_masks_for_wipe_tower(const ExPolygons &src_masks,
                                                                 const float       delta_scaled,
                                                                 const bool        fallback_to_source)
{
    if (src_masks.empty() || std::abs(delta_scaled) <= EPSILON)
        return src_masks;

    ExPolygons compensated = offset_ex(src_masks, delta_scaled);
    if (!compensated.empty() && compensated.size() > 1)
        compensated = union_ex(compensated);

    if (compensated.empty() && fallback_to_source)
        return src_masks;
    return compensated;
}

static bool local_z_segments_exist(Polylines segments)
{
    for (Polyline &segment : segments) {
        if (segment.is_valid())
            return true;
    }
    return false;
}

static bool extrusion_collection_has_local_z_segment(const ExtrusionEntityCollection &source,
                                                     const ExPolygons               &include_masks)
{
    if (source.entities.empty() || include_masks.empty())
        return false;

    ExtrusionEntityCollection flattened = source.flatten(false);
    for (const ExtrusionEntity *entity : flattened.entities) {
        if (const auto *path = dynamic_cast<const ExtrusionPath*>(entity)) {
            if (local_z_segments_exist(intersection_pl(Polylines{path->polyline}, include_masks)))
                return true;
        } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath*>(entity)) {
            for (const ExtrusionPath &path : multipath->paths) {
                if (local_z_segments_exist(intersection_pl(Polylines{path.polyline}, include_masks)))
                    return true;
            }
        } else if (const auto *loop = dynamic_cast<const ExtrusionLoop*>(entity)) {
            for (const ExtrusionPath &path : loop->paths) {
                if (local_z_segments_exist(intersection_pl(Polylines{path.polyline}, include_masks)))
                    return true;
            }
        }
    }

    return false;
}

static bool layer_has_local_z_extrusions(const Layer &layer, const ExPolygons &pass_masks, bool include_infill)
{
    if (pass_masks.empty())
        return false;

    for (const LayerRegion *layer_region : layer.regions()) {
        for (const ExtrusionEntity *entity : layer_region->perimeters.entities) {
            const auto *extrusions = dynamic_cast<const ExtrusionEntityCollection*>(entity);
            if (extrusions == nullptr)
                continue;
            if (extrusion_collection_has_local_z_segment(*extrusions, pass_masks))
                return true;
        }
        if (!include_infill)
            continue;
        for (const ExtrusionEntity *entity : layer_region->fills.entities) {
            const auto *extrusions = dynamic_cast<const ExtrusionEntityCollection*>(entity);
            if (extrusions == nullptr)
                continue;
            if (extrusion_collection_has_local_z_segment(*extrusions, pass_masks))
                return true;
        }
    }

    return false;
}

static inline int shared_local_z_extruder_for_wipe_tower(const std::vector<unsigned int> &lhs,
                                                         const std::vector<unsigned int> &rhs)
{
    for (unsigned int extruder_id : lhs) {
        if (std::find(rhs.begin(), rhs.end(), extruder_id) != rhs.end())
            return static_cast<int>(extruder_id);
    }
    return -1;
}

// True when a Ratio (mixed color sublayer) pass prints on one of these layers.
static bool local_z_layers_have_ratio_pass(const std::vector<GCode::LayerToPrint> &layers)
{
    for (const GCode::LayerToPrint &layer_to_print : layers) {
        if (layer_to_print.object_layer == nullptr)
            continue;
        const PrintObject *print_object =
            layer_to_print.original_object != nullptr ? layer_to_print.original_object : layer_to_print.object();
        if (print_object == nullptr)
            continue;
        const size_t layer_id  = local_z_layer_id(*layer_to_print.object_layer);
        const auto  &intervals = print_object->local_z_intervals();
        const auto  &plans     = print_object->local_z_sublayer_plan();
        for (const LocalZInterval &interval : intervals) {
            if (interval.layer_id != layer_id || !local_z_interval_has_passes(interval, plans))
                continue;
            const size_t end_idx = std::min(plans.size(), interval.first_sublayer_idx + interval.sublayer_count);
            for (size_t plan_idx = interval.first_sublayer_idx; plan_idx < end_idx; ++plan_idx)
                if (plans[plan_idx].ratio_pass)
                    return true;
        }
    }
    return false;
}

static std::vector<LocalZWipeTowerToolchange> collect_local_z_wipe_tower_toolchanges(
    const Print                              &print,
    const std::vector<GCode::LayerToPrint>   &layers,
    int                                       start_extruder)
{
    std::vector<LocalZWipeTowerPassRef> pass_refs;
    const bool  local_z_whole_objects_enabled = print.full_print_config().opt_bool("dithering_local_z_whole_objects");
    const bool  local_z_infill_enabled        = print.full_print_config().opt_bool("dithering_local_z_infill");
    const float local_z_perimeter_mask_expand = float(scale_(LOCAL_Z_PERIMETER_MASK_EXPAND_MM));

    for (size_t layer_to_print_idx = 0; layer_to_print_idx < layers.size(); ++layer_to_print_idx) {
        const GCode::LayerToPrint &layer_to_print = layers[layer_to_print_idx];
        if (layer_to_print.object_layer == nullptr)
            continue;

        const PrintObject *print_object =
            layer_to_print.original_object != nullptr ? layer_to_print.original_object : layer_to_print.object();
        if (print_object == nullptr)
            continue;

        const size_t       layer_id   = local_z_layer_id(*layer_to_print.object_layer);
        const auto        &intervals  = print_object->local_z_intervals();
        const auto        &plans      = print_object->local_z_sublayer_plan();
        const auto interval_it = std::find_if(intervals.begin(), intervals.end(), [layer_id](const LocalZInterval &interval) {
            return interval.layer_id == layer_id;
        });
        if (interval_it == intervals.end() || !local_z_interval_has_passes(*interval_it, plans))
            continue;

        const size_t first_idx = interval_it->first_sublayer_idx;
        const size_t end_idx   = std::min(plans.size(), first_idx + interval_it->sublayer_count);
        for (size_t plan_idx = first_idx; plan_idx < end_idx; ++plan_idx) {
            const SubLayerPlan &plan = plans[plan_idx];
            if (!plan.split_interval)
                continue;

            const size_t plan_mask_slots =
                std::max(plan.painted_masks_by_extruder.size(), plan.fixed_painted_masks_by_extruder.size());
            std::vector<ExPolygons> compensated_masks_by_extruder(plan_mask_slots, ExPolygons());

            ExPolygons fixed_raw_masks_union;
            for (const ExPolygons &fixed_masks : plan.fixed_painted_masks_by_extruder) {
                if (!fixed_masks.empty())
                    append(fixed_raw_masks_union, fixed_masks);
            }
            if (!fixed_raw_masks_union.empty() && fixed_raw_masks_union.size() > 1)
                fixed_raw_masks_union = union_ex(fixed_raw_masks_union);

            const ExPolygons fixed_compensated_guard =
                fixed_raw_masks_union.empty() ?
                    ExPolygons() :
                    local_z_compensate_masks_for_wipe_tower(fixed_raw_masks_union, local_z_perimeter_mask_expand, true);

            for (size_t extruder_id = 0; extruder_id < plan_mask_slots; ++extruder_id) {
                const ExPolygons mixed_raw_masks =
                    extruder_id < plan.painted_masks_by_extruder.size() ? plan.painted_masks_by_extruder[extruder_id] : ExPolygons();
                const ExPolygons fixed_raw_masks =
                    extruder_id < plan.fixed_painted_masks_by_extruder.size() ? plan.fixed_painted_masks_by_extruder[extruder_id] :
                                                                               ExPolygons();
                if (mixed_raw_masks.empty() && fixed_raw_masks.empty())
                    continue;

                ExPolygons compensated;
                if (!mixed_raw_masks.empty()) {
                    ExPolygons compensated_mixed =
                        local_z_compensate_masks_for_wipe_tower(mixed_raw_masks, local_z_perimeter_mask_expand, true);
                    if (local_z_whole_objects_enabled && !fixed_compensated_guard.empty())
                        compensated_mixed = diff_ex(compensated_mixed, fixed_compensated_guard);
                    if (!compensated_mixed.empty())
                        append(compensated, compensated_mixed);
                }
                if (!fixed_raw_masks.empty())
                    append(compensated, fixed_raw_masks);
                if (!compensated.empty() && compensated.size() > 1)
                    compensated = union_ex(compensated);
                compensated_masks_by_extruder[extruder_id] = std::move(compensated);
            }

            LocalZWipeTowerPassRef pass_ref;
            pass_ref.layer_to_print_idx = layer_to_print_idx;
            pass_ref.plan               = &plan;
            for (size_t extruder_id = 0; extruder_id < plan.painted_masks_by_extruder.size(); ++extruder_id) {
                if (extruder_id >= compensated_masks_by_extruder.size())
                    continue;
                const ExPolygons &pass_masks = compensated_masks_by_extruder[extruder_id];
                if (pass_masks.empty())
                    continue;
                if (layer_has_local_z_extrusions(*layer_to_print.object_layer, pass_masks, local_z_infill_enabled || plan.ratio_pass))
                    pass_ref.extruders.push_back(unsigned(extruder_id));
            }

            if (!pass_ref.extruders.empty())
                pass_refs.emplace_back(std::move(pass_ref));
        }
    }

    std::sort(pass_refs.begin(), pass_refs.end(), [](const LocalZWipeTowerPassRef &lhs, const LocalZWipeTowerPassRef &rhs) {
        assert(lhs.plan != nullptr && rhs.plan != nullptr);
        if (lhs.plan->print_z != rhs.plan->print_z)
            return lhs.plan->print_z < rhs.plan->print_z;
        if (lhs.layer_to_print_idx != rhs.layer_to_print_idx)
            return lhs.layer_to_print_idx < rhs.layer_to_print_idx;
        return lhs.plan->pass_index < rhs.plan->pass_index;
    });

    auto collect_toolchanges_legacy = [&](int start_tool) {
        std::vector<LocalZWipeTowerToolchange> legacy_toolchanges;
        int active_extruder = start_tool;
        size_t pass_ref_idx = 0;
        while (pass_ref_idx < pass_refs.size()) {
            size_t pass_group_end = pass_ref_idx + 1;
            while (pass_group_end < pass_refs.size() &&
                   std::abs(pass_refs[pass_ref_idx].plan->print_z - pass_refs[pass_group_end].plan->print_z) <= EPSILON) {
                ++pass_group_end;
            }

            std::vector<unsigned int> pass_group_extruders;
            for (size_t group_idx = pass_ref_idx; group_idx < pass_group_end; ++group_idx)
                for (unsigned int extruder_id : pass_refs[group_idx].extruders)
                    if (std::find(pass_group_extruders.begin(), pass_group_extruders.end(), extruder_id) == pass_group_extruders.end())
                        pass_group_extruders.push_back(extruder_id);

            std::vector<unsigned int> next_group_extruders;
            if (pass_group_end < pass_refs.size()) {
                size_t next_group_end = pass_group_end + 1;
                while (next_group_end < pass_refs.size() &&
                       std::abs(pass_refs[pass_group_end].plan->print_z - pass_refs[next_group_end].plan->print_z) <= EPSILON) {
                    ++next_group_end;
                }
                for (size_t group_idx = pass_group_end; group_idx < next_group_end; ++group_idx)
                    for (unsigned int extruder_id : pass_refs[group_idx].extruders)
                        if (std::find(next_group_extruders.begin(), next_group_extruders.end(), extruder_id) == next_group_extruders.end())
                            next_group_extruders.push_back(extruder_id);
            }

            const int preferred_last_extruder =
                shared_local_z_extruder_for_wipe_tower(pass_group_extruders, next_group_extruders);
            const std::vector<unsigned int> ordered_group_extruders =
                LocalZOrderOptimizer::order_bucket_extruders(pass_group_extruders, active_extruder, preferred_last_extruder);

            for (unsigned int extruder_id : ordered_group_extruders) {
                if (active_extruder >= 0 && active_extruder != int(extruder_id))
                    legacy_toolchanges.push_back(LocalZWipeTowerToolchange{unsigned(active_extruder), extruder_id});
                active_extruder = int(extruder_id);
            }

            pass_ref_idx = pass_group_end;
        }

        return legacy_toolchanges;
    };

    const bool dependency_chain_mode =
        !pass_refs.empty() &&
        std::all_of(pass_refs.begin(), pass_refs.end(), [](const LocalZWipeTowerPassRef &pass_ref) {
            return pass_ref.plan != nullptr && pass_ref.plan->dependency_group != 0;
        });
    if (!dependency_chain_mode)
        return collect_toolchanges_legacy(start_extruder);

    struct ChainKey {
        size_t layer_to_print_idx { 0 };
        size_t dependency_group { 0 };

        bool operator<(const ChainKey &rhs) const
        {
            if (layer_to_print_idx != rhs.layer_to_print_idx)
                return layer_to_print_idx < rhs.layer_to_print_idx;
            return dependency_group < rhs.dependency_group;
        }
    };
    struct PassState {
        const LocalZWipeTowerPassRef *pass_ref { nullptr };
        std::vector<unsigned int>     remaining_extruders;
        size_t                        chain_idx { 0 };
        size_t                        chain_pos { 0 };
        bool                          ready { false };
        bool                          completed { false };
    };

    std::map<ChainKey, size_t> chain_index_by_key;
    std::vector<std::vector<size_t>> chains;
    std::vector<PassState>           pass_states;
    pass_states.reserve(pass_refs.size());
    for (const LocalZWipeTowerPassRef &pass_ref : pass_refs) {
        ChainKey chain_key { pass_ref.layer_to_print_idx, pass_ref.plan->dependency_group };
        auto [it_chain, inserted] = chain_index_by_key.emplace(chain_key, chains.size());
        if (inserted)
            chains.emplace_back();

        const size_t chain_idx = it_chain->second;
        const size_t pass_state_idx = pass_states.size();
        pass_states.push_back(PassState{ &pass_ref, pass_ref.extruders, chain_idx, 0, false, false });
        chains[chain_idx].push_back(pass_state_idx);
    }

    for (std::vector<size_t> &chain : chains) {
        std::sort(chain.begin(), chain.end(), [&pass_states](size_t lhs_idx, size_t rhs_idx) {
            const SubLayerPlan &lhs = *pass_states[lhs_idx].pass_ref->plan;
            const SubLayerPlan &rhs = *pass_states[rhs_idx].pass_ref->plan;
            if (lhs.dependency_order != rhs.dependency_order)
                return lhs.dependency_order < rhs.dependency_order;
            if (std::abs(lhs.print_z - rhs.print_z) > EPSILON)
                return lhs.print_z < rhs.print_z;
            return lhs.pass_index < rhs.pass_index;
        });
        for (size_t chain_pos = 0; chain_pos < chain.size(); ++chain_pos)
            pass_states[chain[chain_pos]].chain_pos = chain_pos;
        if (!chain.empty())
            pass_states[chain.front()].ready = true;
    }

    auto pass_contains_extruder = [](const PassState &pass_state, unsigned int extruder_id) {
        return std::find(pass_state.remaining_extruders.begin(), pass_state.remaining_extruders.end(), extruder_id) !=
               pass_state.remaining_extruders.end();
    };

    auto choose_ready_extruder = [&](int active_extruder) -> int {
        std::vector<unsigned int> ready_extruders;
        for (const PassState &pass_state : pass_states) {
            if (!pass_state.ready || pass_state.completed)
                continue;
            for (unsigned int extruder_id : pass_state.remaining_extruders)
                if (std::find(ready_extruders.begin(), ready_extruders.end(), extruder_id) == ready_extruders.end())
                    ready_extruders.push_back(extruder_id);
        }
        if (ready_extruders.empty())
            return -1;
        if (active_extruder >= 0 &&
            std::find(ready_extruders.begin(), ready_extruders.end(), unsigned(active_extruder)) != ready_extruders.end()) {
            return active_extruder;
        }

        int    best_extruder = -1;
        size_t best_ready_count = 0;
        size_t best_future_count = 0;
        for (unsigned int extruder_id : ready_extruders) {
            size_t ready_count = 0;
            size_t future_count = 0;
            for (const PassState &pass_state : pass_states) {
                if (pass_state.completed || !pass_contains_extruder(pass_state, extruder_id))
                    continue;
                ++future_count;
                if (pass_state.ready)
                    ++ready_count;
            }

            if (best_extruder < 0 ||
                ready_count > best_ready_count ||
                (ready_count == best_ready_count && future_count > best_future_count) ||
                (ready_count == best_ready_count && future_count == best_future_count && extruder_id < unsigned(best_extruder))) {
                best_extruder = int(extruder_id);
                best_ready_count = ready_count;
                best_future_count = future_count;
            }
        }
        return best_extruder;
    };

    std::vector<LocalZWipeTowerToolchange> toolchanges;
    int                                    active_extruder = start_extruder;
    size_t                                 completed_passes = 0;
    while (completed_passes < pass_states.size()) {
        const int chosen_extruder = choose_ready_extruder(active_extruder);
        if (chosen_extruder < 0) {
            BOOST_LOG_TRIVIAL(warning) << "Local-Z wipe tower dependency scheduler deadlocked, falling back"
                                       << " start_extruder=" << start_extruder
                                       << " pass_count=" << pass_refs.size();
            return collect_toolchanges_legacy(start_extruder);
        }

        if (active_extruder >= 0 && active_extruder != chosen_extruder)
            toolchanges.push_back(LocalZWipeTowerToolchange{unsigned(active_extruder), unsigned(chosen_extruder)});
        active_extruder = chosen_extruder;

        bool                completed_any = false;
        std::vector<size_t> newly_completed;
        for (size_t pass_state_idx = 0; pass_state_idx < pass_states.size(); ++pass_state_idx) {
            PassState &pass_state = pass_states[pass_state_idx];
            if (!pass_state.ready || pass_state.completed)
                continue;

            auto it_extruder = std::find(pass_state.remaining_extruders.begin(),
                                         pass_state.remaining_extruders.end(),
                                         unsigned(chosen_extruder));
            if (it_extruder == pass_state.remaining_extruders.end())
                continue;

            pass_state.remaining_extruders.erase(it_extruder);
            completed_any = true;
            if (pass_state.remaining_extruders.empty())
                newly_completed.push_back(pass_state_idx);
        }

        if (!completed_any) {
            BOOST_LOG_TRIVIAL(warning) << "Local-Z wipe tower dependency scheduler made no progress, falling back"
                                       << " start_extruder=" << start_extruder
                                       << " active_extruder=" << active_extruder
                                       << " chosen_extruder=" << chosen_extruder
                                       << " pass_count=" << pass_refs.size();
            return collect_toolchanges_legacy(start_extruder);
        }

        for (size_t pass_state_idx : newly_completed) {
            PassState &pass_state = pass_states[pass_state_idx];
            if (pass_state.completed)
                continue;

            pass_state.ready = false;
            pass_state.completed = true;
            ++completed_passes;

            const std::vector<size_t> &chain = chains[pass_state.chain_idx];
            const size_t next_chain_pos = pass_state.chain_pos + 1;
            if (next_chain_pos < chain.size())
                pass_states[chain[next_chain_pos]].ready = true;
        }
    }

    BOOST_LOG_TRIVIAL(info) << "Local-Z wipe tower dependency scheduler"
                            << " start_extruder=" << start_extruder
                            << " pass_count=" << pass_refs.size()
                            << " chain_count=" << chains.size()
                            << " toolchanges=" << toolchanges.size();
    return toolchanges;
}

} // namespace

//BBS
// ORCA: Now this is a parameter
//float Print::min_skirt_length = 0;

void Print::clear()
{
	std::scoped_lock<std::mutex> lock(this->state_mutex());
    // The following call should stop background processing if it is running.
    this->invalidate_all_steps();
	for (PrintObject *object : m_objects)
		delete object;
	m_objects.clear();
    m_print_regions.clear();
    m_model.clear_objects();
    m_same_shrinkage_compensations = false;
    m_shrinkage_compensation = Vec3d::Ones();
    // Ultra (dual-nozzle): drop any stale grouping result so a re-sliced job recomputes it.
    m_nozzle_group_result.reset();
    m_by_object_plan.clear();
    m_object_wipe_towers.clear();
    m_object_towers_signature.clear();
    m_object_tower_statistics.clear();
    m_tool_ordering_reach.clear();
    m_planned_unprintable_filaments.clear();
    m_prime_into_model_signature.clear();
    m_filament_map_decided = false;
    m_decided_filament_map.clear();
    m_filament_map_decision.reset();
    m_support_interface_temperatures = {};
    m_object_temperature_deltas      = {};
    m_printed_temperature_deltas     = {};
    m_borrowed_support_filaments.clear();
}

void apply_support_interface_temperatures(ConfigBase &config, const std::map<unsigned int, int> &temperatures)
{
    if (temperatures.empty())
        return;
    const size_t filaments = flow_variant_filament_count(config);
    for (const char *key : {"nozzle_temperature", "nozzle_temperature_initial_layer"}) {
        auto *opt = config.option<ConfigOptionInts>(key);
        if (opt == nullptr || opt->values.empty())
            continue;
        // Slots first, then writes: a short vector (one value read by every filament through get_at's
        // clamp) is widened so the other filaments keep reading what they read before.
        std::vector<std::pair<size_t, int>> writes;
        for (const auto &[filament, temperature] : temperatures)
            if (filament < filaments)
                writes.emplace_back(get_config_idx(config, ConfigFlowDomain::Filament, filament), temperature);
        for (const auto &[slot, temperature] : writes) {
            if (slot >= opt->values.size())
                opt->values.resize(slot + 1, opt->values.front());
            opt->values[slot] = temperature;
        }
    }
}

SupportInterfaceTemperatures Print::resolve_support_interface_temperatures() const
{
    SupportInterfaceTemperatures out;
    const size_t filaments = m_config.filament_diameter.size();
    // Filaments printing part of a model anywhere on the plate (walls, infill, painted, mixed components).
    std::set<unsigned int> model_filaments;
    bool any_set = false;
    for (const PrintObject *object : m_objects)
        any_set |= object->config().support_interface_nozzle_temperature.value > 0 && object->has_support_material();
    if (!any_set)
        return out;
    for (const PrintObject *object : m_objects)
        for (unsigned int f : object->object_extruders())
            model_filaments.insert(f);
    auto add_ignored = [&out](SupportInterfaceTemperatures::Ignored reason, int filament, int temperature, const std::string &object) {
        SupportInterfaceTemperatures::IgnoredEntry e{reason, filament, temperature, object};
        if (std::find(out.ignored.begin(), out.ignored.end(), e) == out.ignored.end())
            out.ignored.push_back(std::move(e));
    };
    for (const PrintObject *object : m_objects) {
        const PrintObjectConfig &cfg         = object->config();
        const int                temperature = cfg.support_interface_nozzle_temperature.value;
        if (temperature <= 0 || !object->has_support_material())
            continue;
        const std::string &name  = object->model_object()->name;
        const int          iface = cfg.support_interface_filament.value;
        if (iface <= 0 || size_t(iface) > filaments) {
            // "Current filament" or a mixed (virtual) filament: no one filament to set.
            add_ignored(SupportInterfaceTemperatures::Ignored::NoInterfaceFilament, -1, temperature, name);
            continue;
        }
        const unsigned int filament = unsigned(iface - 1);
        if (cfg.support_filament_matching.value) {
            // Chameleon picks the interface filament per wall, from the model filaments.
            add_ignored(SupportInterfaceTemperatures::Ignored::FilamentMatching, int(filament), temperature, name);
            continue;
        }
        if (model_filaments.count(filament)) {
            add_ignored(SupportInterfaceTemperatures::Ignored::PrintsModel, int(filament), temperature, name);
            continue;
        }
        if (auto it = out.temperatures.find(filament); it != out.temperatures.end()) {
            if (it->second != temperature)
                add_ignored(SupportInterfaceTemperatures::Ignored::Conflict, int(filament), temperature, name);
            continue;
        }
        out.temperatures.emplace(filament, temperature);
    }
    return out;
}

const PrintConfig &Print::config_with_interface_temperatures(PrintConfig &storage) const
{
    if (m_support_interface_temperatures.temperatures.empty() && m_printed_temperature_deltas.plate.empty())
        return m_config;
    storage = m_config;
    apply_support_interface_temperatures(storage, m_support_interface_temperatures.temperatures);
    // Object filament overrides PR 5, case A. A filament with an interface temperature never has one (resolve below).
    apply_object_temperature_deltas(storage, m_printed_temperature_deltas.plate);
    return storage;
}

const PrintConfig &Print::config_with_object_temperatures(PrintConfig &storage, const PrintObject *object) const
{
    const PrintConfig &plate = this->config_with_interface_temperatures(storage);
    if (object == nullptr || this->object_temperature_deltas().by_object.empty())
        return plate;
    const ObjectFilamentOverrideValues values = resolve_object_filament_overrides(object->config());
    std::map<unsigned int, int>        deltas;
    for (unsigned int f : this->object_temperature_deltas().by_object)
        if (const int delta = values.temperature_delta_for(f); delta != 0)
            deltas.emplace(f, delta);
    if (deltas.empty())
        return plate;
    if (&plate != &storage)
        storage = plate;
    apply_object_temperature_deltas(storage, deltas);
    return storage;
}

std::set<unsigned int> Print::object_filaments_for_temperature(const PrintObject &object) const
{
    const size_t           filaments = m_config.filament_diameter.size();
    std::set<unsigned int> out;
    for (unsigned int f : object.object_extruders())
        if (f < filaments)
            out.insert(f);
    const PrintObjectConfig &cfg = object.config();
    auto add_1based = [&out, filaments](int id) {
        if (id > 0 && size_t(id) <= filaments)
            out.insert(unsigned(id - 1));
    };
    // Free support (filament 0) prints with a filament of the layer, not always one of these: borrowed_support_filaments().
    if (object.has_support_material()) {
        add_1based(cfg.support_filament.value);
        add_1based(cfg.support_interface_filament.value);
    }
    if (cfg.brim_type.value != btNoBrim)
        add_1based(cfg.brim_filament_id.value);
    return out;
}

const std::set<unsigned int> &Print::borrowed_support_filaments(const PrintObject &object) const
{
    static const std::set<unsigned int> none;
    for (size_t i = 0; i < m_borrowed_support_filaments.size() && i < m_objects.size(); ++i)
        if (m_objects[i] == &object)
            return m_borrowed_support_filaments[i];
    return none;
}

// Free support is given to a filament of its layer (support_layer_filaments()), the one the layer starts with when its nozzle
// reaches it: by layer that may be another object's on every printer, by object it is on the dual-nozzle ones when the
// object's own filaments do not reach it.
std::vector<std::set<unsigned int>> Print::collect_borrowed_support_filaments() const
{
    std::vector<std::set<unsigned int>> out(m_objects.size());
    const size_t                        filaments = m_config.filament_diameter.size();
    std::optional<SupportReach>         reach;
    auto collect = [&](size_t idx, const ToolOrdering &ordering) {
        const PrintObject       &object = *m_objects[idx];
        const PrintObjectConfig &cfg    = object.config();
        if (ordering.empty() || (cfg.support_filament.value != 0 && cfg.support_interface_filament.value != 0))
            return;
        if (!reach)
            reach.emplace(*this);
        const std::set<unsigned int> own = this->object_filaments_for_temperature(object);
        for (const SupportLayer *layer : object.support_layers()) {
            if (layer->support_fills.entities.empty())
                continue;
            const LayerTools &tools = ordering.tools_for_layer(layer->print_z);
            if (tools.extruders.empty())
                continue;
            // As the export asks (GCode::process_layer()).
            const LayerToolsGradientObject gradient_scope(tools, &object);
            const SupportFilaments         chosen = support_layer_filaments(*this, object, *layer, tools, tools.extruders, *reach);
            const ExtrusionRole            role   = layer->support_fills.role();
            const bool has_base = role == erMixed || role == erSupportMaterial || role == erSupportTransition;
            for (const auto &[printed, f] : { std::make_pair(has_base, chosen.base_filament),
                                              std::make_pair(support_role_needs_interface_extruder(role), chosen.interface_filament) })
                if (printed && f < filaments && own.count(f) == 0)
                    out[idx].insert(f);
        }
    };
    if (m_config.print_sequence.value == PrintSequence::ByObject && !this->has_wipe_tower()) {
        std::set<int> seen; // copies share an ordering
        for (const ByObjectBlock &block : m_by_object_plan.blocks) {
            if (block.ordering < 0 || !seen.insert(block.ordering).second)
                continue;
            const auto it = std::find(m_objects.begin(), m_objects.end(), block.instance->print_object);
            if (it != m_objects.end())
                collect(size_t(it - m_objects.begin()), m_by_object_plan.orderings[size_t(block.ordering)].tool_ordering);
        }
    } else {
        const ToolOrdering &ordering = this->has_wipe_tower() ? m_wipe_tower_data.tool_ordering : m_tool_ordering;
        for (size_t i = 0; i < m_objects.size(); ++i)
            collect(i, ordering);
    }
    return out;
}

void Print::resolve_printed_temperature_deltas()
{
    m_borrowed_support_filaments.clear();
    m_printed_temperature_deltas = m_object_temperature_deltas;
    if (this->calib_mode() != CalibMode::Calib_None ||
        std::none_of(m_objects.begin(), m_objects.end(), [](const PrintObject *object) {
            return resolve_object_filament_overrides(object->config()).nozzle_temperature_delta.has_value();
        }))
        return;
    m_borrowed_support_filaments = this->collect_borrowed_support_filaments();
    if (std::any_of(m_borrowed_support_filaments.begin(), m_borrowed_support_filaments.end(), [](const auto &f) { return !f.empty(); }))
        m_printed_temperature_deltas = this->resolve_object_temperature_deltas(m_borrowed_support_filaments);
}

// Object filament overrides PR 5 (design 7.2, D7 / D8): per filament, the deltas of every object that may print with it.
ObjectTemperatureDeltas Print::resolve_object_temperature_deltas(const std::vector<std::set<unsigned int>> &borrowed) const
{
    ObjectTemperatureDeltas out;
    // Calibration plates never take overrides (ObjectFilamentOverrides::init()).
    if (this->calib_mode() != CalibMode::Calib_None)
        return out;
    std::vector<ObjectFilamentOverrideValues> values;
    values.reserve(m_objects.size());
    bool any_set = false;
    for (const PrintObject *object : m_objects) {
        values.emplace_back(resolve_object_filament_overrides(object->config()));
        any_set |= values.back().nozzle_temperature_delta.has_value();
    }
    if (!any_set)
        return out;
    // Print by object takes the by-object path of the export only without a plate tower (GCode::_do_export).
    const bool by_object = m_config.print_sequence.value == PrintSequence::ByObject && !this->has_wipe_tower();
    const bool clt       = m_config.consistent_layer_time.value;
    // filament -> (object index, delta) of every object that may print with it.
    std::map<unsigned int, std::vector<std::pair<size_t, int>>> users;
    for (size_t i = 0; i < m_objects.size(); ++i)
        for (unsigned int f : this->object_filaments_for_temperature(*m_objects[i]))
            users[f].emplace_back(i, values[i].temperature_delta_for(f));
    // By object, support in another object's filament is one more block that filament prints in.
    if (by_object)
        for (size_t i = 0; i < borrowed.size() && i < m_objects.size(); ++i)
            for (unsigned int f : borrowed[i])
                users[f].emplace_back(i, values[i].temperature_delta_for(f));
    auto add_ignored = [&out](ObjectTemperatureDeltas::Ignored reason, unsigned int filament, int delta, const std::string &object) {
        ObjectTemperatureDeltas::IgnoredEntry e{ reason, int(filament), delta, object };
        if (std::find(out.ignored.begin(), out.ignored.end(), e) == out.ignored.end())
            out.ignored.push_back(std::move(e));
    };
    for (const auto &[filament, list] : users) {
        const bool any_delta = std::any_of(list.begin(), list.end(), [](const auto &e) { return e.second != 0; });
        if (!any_delta)
            continue;
        if (m_support_interface_temperatures.temperatures.count(filament) != 0) {
            for (const auto &[i, delta] : list)
                if (delta != 0)
                    add_ignored(ObjectTemperatureDeltas::Ignored::InterfaceTemperature, filament, delta, m_objects[i]->model_object()->name);
            continue;
        }
        const int  first = list.front().second;
        const bool same  = std::all_of(list.begin(), list.end(), [first](const auto &e) { return e.second == first; });
        if (same) {
            out.plate.emplace(filament, first);
            continue;
        }
        if (by_object) {
            out.by_object.insert(filament);
            continue;
        }
        for (const auto &[i, delta] : list) {
            if (delta == 0)
                continue;
            if (values[i].temperature_change_in_layers && !clt)
                out.in_layers.insert(filament);
            else
                add_ignored(values[i].temperature_change_in_layers ? ObjectTemperatureDeltas::Ignored::ConsistentLayerTime :
                                                                     ObjectTemperatureDeltas::Ignored::SharedByLayer,
                            filament, delta, m_objects[i]->model_object()->name);
        }
    }
    // By layer it changes nothing for the objects whose filament it is: the tower and their parts keep the temperature the
    // filament has. The support takes its object's inside the layer when that object opts in.
    if (!by_object)
        for (size_t i = 0; i < borrowed.size() && i < m_objects.size(); ++i)
            for (unsigned int f : borrowed[i]) {
                const int  delta = values[i].temperature_delta_for(f);
                const auto plate = out.plate.find(f);
                if (delta == 0 || (plate != out.plate.end() && plate->second == delta))
                    continue;
                if (m_support_interface_temperatures.temperatures.count(f) != 0)
                    add_ignored(ObjectTemperatureDeltas::Ignored::InterfaceTemperature, f, delta, m_objects[i]->model_object()->name);
                else if (values[i].temperature_change_in_layers && !clt)
                    out.in_layers.insert(f);
                else
                    add_ignored(values[i].temperature_change_in_layers ? ObjectTemperatureDeltas::Ignored::ConsistentLayerTime :
                                                                         ObjectTemperatureDeltas::Ignored::SharedByLayer,
                                f, delta, m_objects[i]->model_object()->name);
            }
    return out;
}

// Ultra (dual-nozzle): classify each filament as model-only / support-only / hybrid from object extruder
// usage and support-filament assignments. Config-derived, cheap; feeds the grouping context.
std::vector<FilamentUsageType> Print::get_filament_usage_type() const
{
    std::vector<FilamentUsageType> filament_usage_types;
    std::set<int> model_filaments, support_filaments; // 0-based
    for (auto* obj : m_objects) {
        auto obj_filaments = obj->object_extruders();
        model_filaments.insert(obj_filaments.begin(), obj_filaments.end());
        int support_fil           = obj->config().support_filament - 1;
        int support_interface_fil = obj->config().support_interface_filament - 1;
        if (support_fil >= 0) support_filaments.insert(support_fil);
        if (support_interface_fil >= 0) support_filaments.insert(support_interface_fil);
    }
    for (int idx = 0; idx < m_config.filament_type.size(); ++idx) {
        bool is_model   = model_filaments.count(idx) > 0;
        bool is_support = support_filaments.count(idx) > 0;
        if (is_model && is_support)
            filament_usage_types.emplace_back(FilamentUsageType::Hybrid);
        else if (is_support)
            filament_usage_types.emplace_back(FilamentUsageType::SupportOnly);
        else
            filament_usage_types.emplace_back(FilamentUsageType::ModelOnly);
    }
    return filament_usage_types;
}

// Ultra (dual-nozzle): stubbed empty. The BBS versions derive per-nozzle physical/flow reachability from
// the filament_printable bitmask and the filament/extruder variant subsystem, neither of which is ported.
// Empty means the grouper imposes no hardware reachability constraint (color grouping still applies).
std::vector<std::set<int>> Print::get_physical_unprintable_filaments(const std::vector<unsigned int>& /*used_filaments*/) const
{
    return std::vector<std::set<int>>(m_config.nozzle_diameter.size());
}

std::map<int, std::set<NozzleVolumeType>> Print::get_filament_unprintable_flow(const std::vector<unsigned int>& /*used_filaments*/) const
{
    return {};
}

// Dual-nozzle reach, plate-local. Fewer than two nozzles, or a profile without extruder_printable_area
// (single-nozzle machines, the four-toolhead U1) gives an empty result, which every caller treats as
// "no constraint".
ExtruderAreas Print::get_extruder_areas() const
{
    if (m_config.nozzle_diameter.size() < 2)
        return {};
    return extruder_areas_from_config(m_config);
}

bool Print::has_fixed_tools() const
{
    const size_t nozzles = m_config.nozzle_diameter.size();
    return nozzles >= 2 && !m_config.single_extruder_multi_material.value && !is_bambu_grouping_machine(m_config, nozzles);
}

int Print::fixed_tool_of_filament(unsigned int filament) const
{
    if (!this->has_fixed_tools())
        return -1;
    return m_print_mode.copy_or_mirror() ? 0 : int(physical_extruder_for_filament(m_config, filament + 1));
}

ExtruderAreas Print::fixed_tool_areas() const
{
    if (!this->has_fixed_tools())
        return {};
    ExtruderAreas areas = this->get_extruder_areas();
    if (print_mode_exclude_area(m_print_mode, m_config) != nullptr) {
        const size_t nozzles = m_config.nozzle_diameter.size();
        if (!areas.multi()) {
            Polygon bed;
            bed.points = get_bed_shape(m_config);
            areas.printable.assign(nozzles, Polygons{ bed });
            areas.heights.assign(nozzles, 0.);
        }
        // Print::apply() made the mode's area the bed_exclude_area.
        const Polygons kept_free = get_bed_excluded_area(m_config);
        for (Polygons &area : areas.printable)
            area = diff(area, kept_free);
        // The strips and the shared part are not asked for in these modes: one head lays every line.
        areas.shared = areas.printable.front();
        areas.unprintable.clear();
        areas.only.clear();
        return areas;
    }
    if (!areas.multi() || (!areas.has_exclusive_regions() && !areas.has_height_limits()))
        return {};
    return areas;
}

std::vector<Polygons> Print::get_extruder_printable_polygons() const
{
    return get_extruder_areas().printable;
}

std::vector<Polygons> Print::get_extruder_unprintable_polygons() const
{
    return get_extruder_areas().unprintable;
}

// Called by Print::apply().
// This method only accepts PrintConfig option keys.
bool Print::invalidate_state_by_config_options(const ConfigOptionResolver &new_config, const std::vector<t_config_option_key> &opt_keys)
{
    if (opt_keys.empty())
        return false;

    // Cache the plenty of parameters, which influence the G-code generator only,
    // or they are only notes not influencing the generated G-code.
    static std::unordered_set<std::string> steps_gcode = {
        // Per-nozzle process P1: the names only reach the G-code's config block; the values they
        // stand for are the process keys' extruder slots.
        "nozzle_process_presets",
        // Per-nozzle process P8: the tools' changes reach the slicer as the values they fill in; the missing list is
        // read by validate() only.
        "nozzle_process_edits",
        "nozzle_process_missing",
        // Per-nozzle process P9: likewise the rack slots' processes (their values are filled in) and the missing slots.
        "nozzle_slot_process_presets",
        "nozzle_slot_process_missing",
        // Chip-scope fix: the tool record of the per-filament values (the values themselves invalidate what they change).
        "nozzle_filament_tool",
        "nozzle_tool_values",
        // Per-nozzle process P4: the per-nozzle filament values reach the slicer as the filament values they set
        // (resolve_filament_nozzle_variants), which invalidate what they change; the physical nozzle declaration
        // is a G-code line.
        "filament_nozzle_variants",
        // Per-nozzle process P6: they reach the slicer as the nozzle_*_line_width arrays they resolve to.
        "process_nozzle_line_widths",
        "line_width_nozzle_diameter",
        "support_filament_nozzle_mapping",
        //BBS
        "additional_cooling_fan_speed",
        "reduce_crossing_wall",
        "max_travel_detour_distance",
        "printable_area",
        //BBS: add bed_exclude_area
        "bed_exclude_area",
        "thumbnail_size",
        "before_layer_change_gcode",
        "enable_pressure_advance",
        "pressure_advance",
        "enable_overhang_bridge_fan",
        "overhang_fan_speed",
        "overhang_fan_threshold",
        "slow_down_for_layer_cooling",
        "default_acceleration",
        "deretraction_speed",
        "close_fan_the_first_x_layers",
        "machine_end_gcode",
        "printing_by_object_gcode",
        "filament_end_gcode",
        // BBS (H2C rack): only read by change_filament_gcode (M620.11 O1 T<len>).
        "filament_retract_length_nc",
        // BBS: only read through the change_filament / machine start / end G-code placeholders
        // (flush_temperatures, flush_volumetric_speeds). filament_cooling_before_tower also drives the
        // tower's "Wipe tower reheat before wipe", so it invalidates psWipeTower (below), as in Bambu Studio.
        "filament_flush_temp",
        "filament_flush_temp_fast",
        "filament_flush_volumetric_speed",
        // BBS: read only by the idle-nozzle pre-cooling / pre-heating of the G-code post-processor.
        // (enable_pre_heating and filament_pre_cooling_temperature also time the tower's ramming: psWipeTower.)
        "filament_preheat_temperature_delta",
        "filament_pre_heating_enabled",
        "hotend_cooling_rate_on_rack",
        "post_process",
        // "plugins" is the derived manifest backing the plugin-picker options; on its own it only
        // affects G-code export. The specific option (e.g. slicing_pipeline_plugin) drives any re-slice.
        "plugins",
        "extruder_clearance_height_to_rod",
        "extruder_clearance_height_to_lid",
        "extruder_clearance_radius",
        // The timelapse position picker, farthest-point timelapse and (Bambu Lab printers) the
        // by-object clearance read these.
        "extruder_clearance_max_radius",
        "farthest_point_timelapse",
        "nozzle_height",
        // EdgeSlicer, curved tops on any printer: the user's head values. The planner's use is in the guard
        // record (curved_tops_guard_inputs), which re-plans the block when it changes; the head check reads them at export.
        "head_nozzle_protrusion",
        "head_max_surface_angle",
        "head_nozzle_contact_record",
        "extruder_colour",
        "extruder_offset",
        "filament_flow_ratio",
        "reduce_fan_stop_start_freq",
        "dont_slow_down_outer_wall",
        "fan_cooling_layer_time",
        "full_fan_speed_layer",
        "initial_layer_fan_speed",
        "fan_kickstart",
        "part_cooling_fan_min_pwm",
        "tool_part_fan_name",
        "fan_speedup_overhangs",
        "fan_speedup_time",
        "filament_colour",
        "filament_multi_colors",
        "filament_colour_mode",
        "default_filament_colour",
        "filament_diameter",
        "filament_density",
        "filament_cost",
        // Only the cost statistics read it (machine time cost); not a slicing input.
        "time_cost",
        "filament_notes",
        // BBS 2.9.1: read only by custom G-code (H3C start / change templates).
        "fins_extrude_safe_temp",
        "outer_wall_acceleration",
        "inner_wall_acceleration",
        "initial_layer_acceleration",
        "first_layer_travel_acceleration",
        "initial_layer_travel_acceleration",
        "first_layer_travel_jerk",
        "top_surface_acceleration",
        "bridge_acceleration",
        "overhang_ramp_acceleration",
        "travel_acceleration",
        "sparse_infill_acceleration",
        "internal_solid_infill_acceleration",
        // BBS
        "supertack_plate_temp_initial_layer",
        "cool_plate_temp_initial_layer",
        "textured_cool_plate_temp_initial_layer",
        "eng_plate_temp_initial_layer",
        "hot_plate_temp_initial_layer",
        "textured_plate_temp_initial_layer",
        "graphic_effect_plate_temp_initial_layer",
        "gcode_add_line_number",
        "layer_change_gcode",
        "time_lapse_gcode",
        "fan_min_speed",
        "fan_max_speed",
        "printable_height",
        "slow_down_min_speed",
        "max_volumetric_extrusion_rate_slope",
        "max_volumetric_extrusion_rate_slope_segment_length",
        "extrusion_rate_smoothing_external_perimeter_only",
        "reduce_infill_retraction_mode",
        "filament_metal_stickiness",
        // Bambu Studio 02.09.01.70 filament overhang overrides: read only by GCode::_extrude and the estimator
        // preparation of the G-code export.
        "override_process_overhang_speed",
        "filament_enable_overhang_speed",
        "filament_overhang_1_4_speed",
        "filament_overhang_2_4_speed",
        "filament_overhang_3_4_speed",
        "filament_overhang_4_4_speed",
        "filament_overhang_totally_speed",
        "filament_bridge_speed",
        "filename_format",
        "retraction_minimum_travel",
        "retract_before_wipe",
        // Orca:
        "retract_after_wipe",
        "retract_when_changing_layer",
        "retraction_length",
        "retract_length_toolchange",
        "z_hop",
        "travel_slope",
        "retract_lift_above",
        "retract_lift_below", 
        "retract_lift_enforce",
        "retract_restart_extra",
        "retract_restart_extra_toolchange",
        "retraction_speed",
        "use_firmware_retraction",
        "slow_down_layer_time",
        "standby_temperature_delta",
        "preheat_time",
        "delta_temperature",
        "preheat_steps",
        // Edge: the file header and the config-block switch only affect G-code export
        // (upstream falls through to invalidate_all_steps).
        "file_start_gcode",
        "gcode_skip_config_block",
        "machine_start_gcode",
        "filament_start_gcode",
        // Edge: OrcaSlicer #11784's process / filament role-change templates only affect G-code export.
        "process_change_extrusion_role_gcode",
        "filament_change_extrusion_role_gcode",
        "change_filament_gcode",
        "wipe",
        // BBS
        "wipe_distance",
        "curr_bed_type",
        "nozzle_volume",
        // Edge: only the GUI and the CLI read it, to seed flush_multiplier.
        "printer_flush_multiplier",
        "nozzle_hrc",
        "required_nozzle_HRC",
        "upward_compatible_machine",
        "is_infill_first",
        "first_layer_infill_first",
        // Orca
        "chamber_temperature",
        "chamber_minimal_temperature",
        "thumbnails",
        "thumbnails_format",
        "center_of_surface_pattern",
        "separated_infills",
        "seam_gap",
        "role_based_wipe_speed",
        "wipe_speed",
        // Bambu Studio 2.9.1: the wipe before a tool change (Wipe::wipe).
        "prime_tower_wipe_speed",
        "prime_tower_wipe_distance",
        "use_relative_e_distances",
        "accel_to_decel_enable",
        "accel_to_decel_factor",
        "wipe_on_loops",
        "wipe_inward",
        "wipe_inward_distance",
        "retract_after_outer_wall",
        "gcode_comments",
        "gcode_label_objects", 
        "exclude_object",
        "exclude_object_tolerance",
        "support_material_interface_fan_speed",
        "internal_bridge_fan_speed", // ORCA: Add support for separate internal bridge fan speed control
        "ironing_fan_speed",
        // Bambu Studio 02.09.01.70: read by CoolingBuffer and the start/end G-code only.
        "close_additional_fan_first_x_layers",
        "first_x_layer_fan_speed",
        "additional_fan_full_speed_layer",
        "optional_cooling_fan_speed",
        "close_optional_fan_first_x_layers",
        "first_x_layer_optional_fan_speed",
        "optional_fan_full_speed_layer",
        "pre_start_fan_time",
        "sync_auxiliary_fan_to_second_fan",
        "aux_fan_independent_control",
        "aux_fan_standard_side",
        "single_extruder_multi_material_priming",
        "cooling_filter_enabled",
        "volumetric_speed_coefficients",
        "activate_air_filtration",
        "activate_air_filtration_during_print",
        "activate_air_filtration_on_completion",
        "during_print_exhaust_fan_speed",
        "complete_print_exhaust_fan_speed",
        "activate_chamber_temp_control",
        "manual_filament_change",
        "multiace_purge_from_flush_volumes", // U1 multiACE: ACE_SET_PURGE lines around tool changes
        "enable_power_loss_recovery",
        "disable_m73",
        "bed_leveling_tool", // EdgeSlicer: start G-code placeholder only
        "use_firmware_retraction",
        "enable_long_retraction_when_cut",
        "long_retractions_when_cut",
        "retraction_distances_when_cut",
        "filament_long_retractions_when_cut",
        "filament_retraction_distances_when_cut",
        // Edge: layer-time speed smoothing (G-code export only; no reslice).
        "layer_time_speed_smoothing",
        "layer_time_speed_max_variation",
        "layer_time_speed_max_speedup",
        "layer_time_speed_max_slowdown",
        "layer_time_speed_max_time_increase",
        "layer_time_speed_slowdown_scope",
        // Edge: consistent layer time (G-code export only; CoolingBuffer). The mode switch, the target, the tower
        // and its loops also decide the time tower (PR 4): with the prime tower keys below.
        "consistent_layer_time_tolerance",
        "consistent_layer_time_auto_percentile",
        "consistent_layer_time_max_time_increase",
        "consistent_layer_time_start_layer",
        "consistent_layer_time_max_speedup",
        "consistent_layer_time_max_slowdown",
        "consistent_layer_time_wait",
        "consistent_layer_time_wait_retract",
        "consistent_layer_time_dip",
        "consistent_layer_time_dip_min_wait",
        "consistent_layer_time_tower_min_speed",
        // Edge (consistent layer time PR 10): chosen at slice time; they re-make the infill (below).
        "consistent_layer_time_infill_lines_max",
        "consistent_layer_time_infill_density_max"
    };

    static std::unordered_set<std::string> steps_ignore;

    std::vector<PrintStep> steps;
    std::vector<PrintObjectStep> osteps;
    bool invalidated = false;

    // Edge (consistent layer time PR 10): the extra sparse infill of short layers is chosen at slice time from the mode's
    // target and a prediction of each layer's time (speeds, accelerations, retraction, the time tower). While the range is
    // set, before or after this change, those keys re-make the infill too; its own keys always do.
    {
        const bool clt_infill = consistent_layer_time_infill_requested(m_config, nullptr) ||
                                consistent_layer_time_infill_requested(new_config, nullptr);
        for (const t_config_option_key &opt_key : opt_keys)
            if ((opt_key.rfind("consistent_layer_time_infill_", 0) == 0) ||
                (clt_infill && ((opt_key.rfind("consistent_layer_time", 0) == 0 &&
                                 opt_key.rfind("consistent_layer_time_dip", 0) != 0) || // the dip takes no time
                                opt_key.find("speed") != std::string::npos ||
                                opt_key.find("acceleration") != std::string::npos || opt_key.find("retraction") != std::string::npos ||
                                opt_key.find("prime_tower") != std::string::npos || opt_key.find("wipe_tower") != std::string::npos ||
                                (opt_key.rfind("slow_down", 0) == 0) || opt_key == "enable_prime_tower" ||
                                opt_key == "filament_adaptive_flow_table"))) {
                osteps.emplace_back(posInfill);
                break;
            }
    }

    for (const t_config_option_key &opt_key : opt_keys) {
        if (steps_gcode.find(opt_key) != steps_gcode.end()) {
            // These options only affect G-code export or they are just notes without influence on the generated G-code,
            // so there is nothing to invalidate.
            steps.emplace_back(psGCodeExport);
            // Edge (U1 tower pre-cool): with enable_pre_heating the Type 2 tower reads whether ooze prevention has a
            // standby target (WipeTower2::tower_precool_target()). Gating on the old config is safe: the switch
            // invalidates psWipeTower itself when it is part of the same diff.
            if (opt_key == "standby_temperature_delta" && m_config.enable_pre_heating.value)
                steps.emplace_back(psWipeTower);
        } else if (steps_ignore.find(opt_key) != steps_ignore.end()) {
            // These steps have no influence on the G-code whatsoever. Just ignore them.
        } else if (
               opt_key == "filament_volume_type"
            || opt_key == "nozzle_volume_type"
            || opt_key == "filament_flow_support"
            || opt_key == "process_flow_support"
            || opt_key == "printer_flow_support"
            || opt_key == "filament_flow_step_size"
            // Per-nozzle process P1: which extruder slot of the process keys a filament reads.
            || opt_key == "print_extruder_id"
            || opt_key == "print_extruder_variant"
            || opt_key == "process_extruder_values"
            // Per-nozzle process P2: which nozzle a filament prints on decides its widths, flows and speeds.
            || opt_key == "filament_nozzle_assignment"
            // Per-nozzle process P4: the slot model and rack nozzle sizes decide each filament's values and widths.
            || opt_key == "print_extruder_nozzle_diameter"
            || opt_key == "tool_slot_model"
            || opt_key == "extruder_rack_nozzle_diameter"
            || opt_key == "filament_rack_nozzle_diameter"
            // Per-nozzle process P7: an overridden nozzle size (Print::apply wrote it into nozzle_diameter already).
            || opt_key == "nozzle_diameter_override"
            // Per-nozzle process P9: rack slot pins, the project's rack sizes and the per-filament process slots decide each
            // filament's nozzle, size and values.
            || opt_key == "filament_rack_nozzle_slot"
            || opt_key == "extruder_rack_nozzle_override"
            || opt_key == "nozzle_filament_process_slot") {
            // Snapmaker: switching a filament's flow variant changes the values read out of
            // flow-variant arrays without the arrays themselves changing.
            invalidated |= this->invalidate_all_steps();
        } else if (
               opt_key == "skirt_type"
            || opt_key == "skirt_loops"
            || opt_key == "skirt_speed"
            || opt_key == "skirt_height"
            || opt_key == "min_skirt_length"
            || opt_key == "single_loop_draft_shield"
            || opt_key == "draft_shield"
            || opt_key == "skirt_distance"
            || opt_key == "skirt_start_angle"
            || opt_key == "ooze_prevention"
            || opt_key == "wipe_tower_x"
            || opt_key == "wipe_tower_y"
            || opt_key == "wipe_tower_rotation_angle") {
            // Orca #15144: the tower G-code is position-independent (position and rotation are applied
            // at export), except that the wait_for_temp_on_wipe_tower park bakes a bed-relative side
            // choice into it (WipeTower2::toolchange_Change), so regenerate the tower when it moves.
            // Gating on the old config is safe: both inputs of wait_for_temp_enabled invalidate
            // psWipeTower themselves when they are part of the same diff.
            // Shared tool pass S3: the groups were planned with the tower where it stood (objects near it group with
            // nothing), so they are planned again when it moves.
            if ((opt_key == "wipe_tower_x" || opt_key == "wipe_tower_y" || opt_key == "wipe_tower_rotation_angle")
                && (WipeTower2::wait_for_temp_enabled(m_config) || m_tool_ordering.shared_pass().watches_positions))
                steps.emplace_back(psWipeTower);
            // Edge (U1 tower pre-cool): the Type 2 tower pre-cools only with ooze prevention on
            // (WipeTower2::tower_precool_target()); same old-config gating as above.
            else if (opt_key == "ooze_prevention" && m_config.enable_pre_heating.value)
                steps.emplace_back(psWipeTower);
            // S3 review (c): a skirt over more than one layer or a draft shield refuses the groups (decision 14).
            else if ((opt_key == "skirt_loops" || opt_key == "skirt_height" || opt_key == "draft_shield")
                     && m_tool_ordering.shared_pass().watches_config)
                steps.emplace_back(psWipeTower);
            steps.emplace_back(psSkirtBrim);
        } else if (
               opt_key == "slicing_pipeline_plugin"
            || opt_key == "print_plugin_config_overrides"
            || opt_key == "initial_layer_print_height"
            || opt_key == "nozzle_diameter"
            || opt_key == "filament_shrink"
            || opt_key == "filament_shrinkage_compensation_z"
            // Bambu Studio 2.9.1 auto circle compensation coefficients (Print.cpp:273-284).
            || opt_key == "circle_compensation_speed"
            || opt_key == "counter_coef_1"
            || opt_key == "counter_coef_2"
            || opt_key == "counter_coef_3"
            || opt_key == "hole_coef_1"
            || opt_key == "hole_coef_2"
            || opt_key == "hole_coef_3"
            || opt_key == "counter_limit_min"
            || opt_key == "counter_limit_max"
            || opt_key == "hole_limit_min"
            || opt_key == "hole_limit_max"
            || opt_key == "diameter_limit"
            || opt_key == "resolution"
            || opt_key == "precise_z_height"
            || opt_key == "dithering_z_step_size"
            || opt_key == "dithering_local_z_mode"
            || opt_key == "enable_mixed_color_sublayer"
            || opt_key == "dithering_local_z_whole_objects"
            || opt_key == "dithering_local_z_direct_multicolor"
            || opt_key == "dithering_step_painted_zones_only"
            || opt_key == "mixed_filament_gradient_mode"
            || opt_key == "mixed_filament_height_lower_bound"
            || opt_key == "mixed_filament_height_upper_bound"
            || opt_key == "mixed_filament_advanced_dithering"
            || opt_key == "mixed_filament_component_bias_enabled"
            || opt_key == "mixed_filament_surface_indentation"
            || opt_key == "mixed_filament_region_collapse"
            || opt_key == "mixed_filament_definitions"
            // Spiral Vase forces different kind of slicing than the normal model:
            // In Spiral Vase mode, holes are closed and only the largest area contour is kept at each layer.
            // Therefore toggling the Spiral Vase on / off requires complete reslicing.
            || opt_key == "spiral_mode"
            // Which of two overlapping parts carves the other is decided inside
            // slices_to_regions(), so toggling it has to re-slice the object.
            || opt_key == "enable_order_independent_overlap_carving") {
            osteps.emplace_back(posSlice);
        } else if (
               opt_key == "print_sequence"
            || opt_key == "filament_type"
            || opt_key == "chamber_temperature"
            || opt_key == "nozzle_temperature_initial_layer"
            || opt_key == "filament_minimal_purge_on_wipe_tower"
            || opt_key == "filament_max_volumetric_speed"
            || opt_key == "filament_adaptive_volumetric_speed"
            || opt_key == "filament_max_print_speed" // Edge: the tower's wall, brim and fill follow it too
            || opt_key == "filament_adaptive_flow_table" // Edge: and the tower's flow follows the table
            || opt_key == "filament_loading_speed"
            || opt_key == "filament_loading_speed_start"
            || opt_key == "filament_unloading_speed"
            || opt_key == "filament_unloading_speed_start"
            || opt_key == "filament_toolchange_delay"
            || opt_key == "filament_cooling_moves"
            || opt_key == "filament_stamping_loading_speed"
            || opt_key == "filament_stamping_distance"
            || opt_key == "filament_cooling_initial_speed"
            || opt_key == "filament_cooling_final_speed"
            || opt_key == "filament_ramming_parameters"
            || opt_key == "filament_multitool_ramming"
            || opt_key == "filament_multitool_ramming_volume"
            || opt_key == "filament_multitool_ramming_flow"
            || opt_key == "filament_max_volumetric_speed"
            || opt_key == "gcode_flavor"
            || opt_key == "single_extruder_multi_material"
            || opt_key == "nozzle_temperature"
            // BBS
            || opt_key == "supertack_plate_temp"
            || opt_key == "cool_plate_temp"
            || opt_key == "textured_cool_plate_temp"
            || opt_key == "eng_plate_temp"
            || opt_key == "hot_plate_temp"
            || opt_key == "textured_plate_temp" 
            || opt_key == "graphic_effect_plate_temp"
            || opt_key == "enable_prime_tower"
            || opt_key == "preload_all_filaments"
            || opt_key == "prime_tower_per_object"
            || opt_key == "prime_tower_width"
            || opt_key == "prime_tower_brim_width"
            || opt_key == "first_layer_print_sequence"
            || opt_key == "other_layers_print_sequence"
            || opt_key == "other_layers_print_sequence_nums" 
            || opt_key == "toolchange_ordering"
            || opt_key == "toolchange_cyclic_order"
            || opt_key == "toolchange_cyclic_first_layer" 
            || opt_key == "wipe_tower_bridging"
            || opt_key == "wipe_tower_extra_flow"
            || opt_key == "wipe_tower_no_sparse_layers"
            || opt_key == "wipe_tower_sparse_layers_combination"
            || opt_key == "flush_volumes_matrix"
            || opt_key == "prime_volume"
            // Bambu Studio Print.cpp:365: the purge mode sets the tower's prime (Saving) and the flush (Fast).
            || opt_key == "prime_volume_mode"
            || opt_key == "support_fast_purge_mode"
            || opt_key == "flush_multiplier_fast"
            || opt_key == "filament_prime_volume"
            || opt_key == "filament_prime_volume_nc"
            || opt_key == "prime_tower_brim_chamfer"
            || opt_key == "prime_tower_brim_chamfer_max_width"
            || opt_key == "flush_into_infill"
            || opt_key == "flush_into_support"
            || opt_key == "initial_layer_infill_speed"
            || opt_key == "travel_speed"
            || opt_key == "travel_speed_z"
            || opt_key == "initial_layer_speed"
            || opt_key == "initial_layer_travel_speed"
            || opt_key == "slow_down_layers"
            || opt_key == "idle_temperature" 
            || opt_key == "filament_tower_ironing_area"
            // BBS: the tower writes "Wipe tower reheat before wipe" from it (Bambu Studio Print.cpp 328).
            || opt_key == "filament_cooling_before_tower"
            // BBS 2.9.1: the nozzle-change ramming the tower plans and writes (WipeTower::ramming), and the
            // pre-cooling that times it.
            || opt_key == "filament_change_length"
            || opt_key == "filament_change_length_nc"
            || opt_key == "filament_ramming_travel_time"
            || opt_key == "filament_ramming_travel_time_nc"
            || opt_key == "filament_ramming_volumetric_speed"
            || opt_key == "filament_ramming_volumetric_speed_nc"
            || opt_key == "filament_idle_travel_cooling_enabled"
            || opt_key == "enable_pre_heating"
            || opt_key == "filament_pre_cooling_temperature"
            || opt_key == "filament_pre_cooling_temperature_nc"
            || opt_key == "hotend_cooling_rate"
            || opt_key == "tower_precool_max_time" // Edge: tower cool phase 3, the dwell WipeTower2 writes
            || opt_key == "wipe_tower_cone_angle"
            || opt_key == "wipe_tower_extra_spacing"
            || opt_key == "wipe_tower_max_purge_speed"
            || opt_key == "prime_tower_acceleration"
            || opt_key == "prime_tower_line_width"
            // Orca #10780 / #15035: the block planner (purge line gap, internal ribs, flat ironing, categories).
            || opt_key == "prime_tower_infill_gap"
            || opt_key == "prime_tower_enable_framework"
            || opt_key == "prime_tower_flat_ironing"
            || opt_key == "filament_adhesiveness_category"
            // Bambu Studio 2.9.1 (Print.cpp:322-361): the H3C tower speed model, tail slowdown, line ironing,
            // side scrape and the purge speed curve; the H3C tower speed is capped by the machine XY limits.
            || opt_key == "prime_tower_feedrate_factor"
            || opt_key == "prime_tower_tail_speed_factor"
            || opt_key == "prime_tower_tail_slowdown_volume"
            || opt_key == "prime_tower_line_ironing"
            || opt_key == "prime_tower_ironing_speed"
            || opt_key == "prime_tower_side_scrape"
            || opt_key == "prime_tower_side_scrape_face"
            || opt_key == "prime_tower_side_scrape_length"
            || opt_key == "prime_tower_side_scrape_height"
            || opt_key == "prime_tower_side_scrape_speed"
            || opt_key == "prime_tower_side_scrape_wall_gap"
            || opt_key == "prime_tower_side_scrape_point_spacing"
            || opt_key == "prime_tower_side_scrape_along_length"
            || opt_key == "filament_prime_tower_speed_factor_curve"
            || opt_key == "machine_max_speed_x"
            || opt_key == "machine_max_speed_y"
            || opt_key == "wipe_tower_wall_type"
            || opt_key == "wipe_tower_extra_rib_length"
            || opt_key == "wipe_tower_rib_width"
            || opt_key == "wipe_tower_fillet_wall"
            || opt_key == "wipe_tower_wall_gap"
            || opt_key == "wipe_tower_stagger_toolchange_start"
            || opt_key == "wipe_tower_material_blocks"
            || opt_key == "flush_into_prime_tower"
            || opt_key == "mixed_layering_shared_pass"
            || opt_key == "wipe_tower_interface_temp"
            || opt_key == "wipe_tower_interface_run_in"
            || opt_key == "wipe_tower_interface_extra_prime"
            || opt_key == "wipe_tower_interface_trigger"
            || opt_key == "wipe_tower_run_in_trigger"
            || opt_key == "enable_tower_interface_features"
            || opt_key == "enable_tower_interface_cooldown_during_tower"
            || opt_key == "filament_tower_interface_print_temp"
            || opt_key == "filament_tower_interface_pre_extrusion_dist"
            || opt_key == "filament_tower_interface_pre_extrusion_length"
            || opt_key == "filament_tower_interface_purge_volume"
            || opt_key == "wipe_tower_filament"
            || opt_key == "wiping_volumes_extruders"
            || opt_key == "dithering_local_z_infill"
            || opt_key == "enable_filament_ramming"
            || opt_key == "tool_change_on_wipe_tower"
            || opt_key == "wait_for_temp_on_wipe_tower"
            || opt_key == "toolchange_prime_in_model"
            || opt_key == "purge_in_prime_tower"
            || opt_key == "wipe_tower_type"
            || opt_key == "z_offset"
            || opt_key == "support_multi_bed_types"
            // Chameleon brim: changes which extruder each brim run prints under
            // (Print::process's psSkirtBrim partition pass) and, when it fires, which
            // extruders psWipeTower's ToolOrdering must know about for layer 0 - both
            // steps need to rerun together, same as the other options in this branch.
            || opt_key == "brim_filament_source"
            // Edge (consistent layer time PR 4): the single-filament time tower, its loops and the layers it is on.
            || opt_key == "consistent_layer_time"
            || opt_key == "consistent_layer_time_target"
            || opt_key == "consistent_layer_time_tower"
            || opt_key == "consistent_layer_time_tower_loops"
            ) {
            steps.emplace_back(psWipeTower);
            steps.emplace_back(psSkirtBrim);
            // Chameleon P2: chameleon_assign_support_interfaces (Print.cpp ~2434) gates
            // the interface-partition pass off for ByObject sequence, but a prior ByLayer
            // pass may have already partitioned support_fills / populated
            // SupportLayer::interface_by_extruder. Toggling print_sequence alone doesn't
            // undo that - the stale partitions survive on the still-valid SupportLayers
            // and keep flowing into ToolOrdering + GCode emission even though the gate
            // says the feature should be off. Force posSupportMaterial to re-run (in
            // either direction) for any object opted into cross-extruder matching
            // (v2.6: support_filament_matching is a plain bool now - the gate below is
            // `.value`, so this check mirrors it), so fresh layers are generated and the
            // gate's decision actually takes effect. Only objects that opted in
            // are checked; other objects on mixed plates are over-invalidated as a result
            // (osteps applies to all objects below), which is accepted rather than
            // threading a per-object condition through the loop.
            if (opt_key == "print_sequence"
                && std::any_of(m_objects.begin(), m_objects.end(), [](const PrintObject *object) {
                       return object->config().support_filament_matching.value;
                   }))
                osteps.emplace_back(posSupportMaterial);
        } else if (opt_key == "filament_soluble"
                || opt_key == "filament_is_support"
                || opt_key == "independent_support_layer_height"
                || opt_key == "top_z_overrides_xy_distance") {
            steps.emplace_back(psWipeTower);
            // Soluble support interface / non-soluble base interface produces non-soluble interface layers below soluble interface layers.
            // Thus switching between soluble / non-soluble interface layer material may require recalculation of supports.
            //FIXME Killing supports on any change of "filament_soluble" is rough. We should check for each object whether that is necessary.
            osteps.emplace_back(posSupportMaterial);
            osteps.emplace_back(posSimplifySupportPath);
        } else if (
               opt_key == "initial_layer_line_width"
            || opt_key == "initial_layer_infill_line_width" // BBS 02.09.01.70 Print.cpp:406
            || opt_key == "nozzle_initial_layer_line_width" // per-nozzle process P5
            || opt_key == "nozzle_line_width" // per-nozzle process P6
            || opt_key == "nozzle_layer_height" // H3C fix: a chosen process's layer height sizes the coarse nozzles' slabs
            || opt_key == "min_layer_height"
            || opt_key == "max_layer_height"
            //|| opt_key == "resolution"
            //BBS: when enable arc fitting, we must re-generate perimeter
            || opt_key == "enable_arc_fitting"
            || opt_key == "print_order"
            || opt_key == "wall_sequence") {
            osteps.emplace_back(posPerimeters);
            osteps.emplace_back(posEstimateCurledExtrusions);
            osteps.emplace_back(posInfill);
            osteps.emplace_back(posSupportMaterial);
			osteps.emplace_back(posSimplifyPath);
            osteps.emplace_back(posSimplifyInfill);
            osteps.emplace_back(posSimplifySupportPath);
            steps.emplace_back(psSkirtBrim);
        }
        else if (opt_key == "z_hop_types") {
            osteps.emplace_back(posDetectOverhangsForLift);
        } else {
            // for legacy, if we can't handle this option let's invalidate all steps
            //FIXME invalidate all steps of all objects as well?
            invalidated |= this->invalidate_all_steps();
            // Continue with the other opt_keys to possibly invalidate any object specific steps.
        }
    }

    sort_remove_duplicates(steps);
    for (PrintStep step : steps)
        invalidated |= this->invalidate_step(step);
    sort_remove_duplicates(osteps);
    for (PrintObjectStep ostep : osteps)
        for (PrintObject *object : m_objects)
            invalidated |= object->invalidate_step(ostep);

    return invalidated;
}

void Print::set_calib_params(const Calib_Params& params) {
    m_calib_params = params;
    m_calib_params.mode = params.mode;
}

bool Print::invalidate_step(PrintStep step)
{
	bool invalidated = Inherited::invalidate_step(step);
    // Propagate to dependent steps.
    if (step != psGCodeExport)
        invalidated |= Inherited::invalidate_step(psGCodeExport);
    return invalidated;
}

// returns true if an object step is done on all objects
// and there's at least one object
bool Print::is_step_done(PrintObjectStep step) const
{
    if (m_objects.empty())
        return false;
    std::scoped_lock<std::mutex> lock(this->state_mutex());
    for (const PrintObject *object : m_objects)
        if (! object->is_step_done_unguarded(step))
            return false;
    return true;
}

// returns 0-based indices of used extruders
std::vector<unsigned int> Print::object_extruders() const
{
    // EdgeSlicer print modes: Single / Copy / Mirror print every object with one filament.
    if (m_print_mode.forced())
        return { unsigned(m_print_mode.filament) };
    std::vector<unsigned int> extruders;
    extruders.reserve(m_print_regions.size() * m_objects.size() * 3);

    //Orca: Collect extruders from all regions.
    for (const PrintObject *object : m_objects)
		for (const PrintRegion &region : object->all_regions())
        	region.collect_object_printing_extruders(*this, extruders);

    for (const PrintObject* object : m_objects)
        append_model_object_extruders(*object->model_object(), extruders);
    sort_remove_duplicates(extruders);
    m_mixed_filament_mgr.expand_0based_extruder_ids(extruders, m_config.filament_diameter.size());
    return extruders;
}

// Appends 0-based indices of the filaments assigned to the volumes of model_object (painting included) and to its height ranges.
void Print::append_model_object_extruders(const ModelObject &mo, std::vector<unsigned int> &extruders)
{
    for (const ModelVolume* mv : mo.volumes) {
        if (mv->is_precise_seam())
            continue; // non-printing helper; get_extruders() also skips these
        std::vector<int> volume_extruders = mv->get_extruders();
        for (int extruder : volume_extruders) {
            assert(extruder > 0);
            extruders.push_back(extruder - 1);
        }
    }

    // layer range
    for (auto layer_range : mo.layer_config_ranges) {
        if (layer_range.second.has("extruder")) {
            //BBS: actually when user doesn't change filament by height range(value is default 0), height range should not save key "extruder".
            //Don't know why height range always save key "extruder" because of no change(should only save difference)...
            //Add protection here to avoid overflow
            auto value = layer_range.second.option("extruder")->getInt();
            if (value > 0)
                extruders.push_back(value - 1);
        }
    }
}

// Edge: whether the colour paint takes over every feature filament of the object's regions. The painted regions
// (generate_print_object_regions(), PrintApply.cpp) take the paint for the walls, the outer one included, the solid
// infill and the surfaces, and for the sparse infill when the paint depth is unlimited, but keep:
// - an ironing filament of its own,
// - an explicit sparse infill filament (Orca #17314); any sparse_infill_filament set on the object, a volume, a
//   material or a height range counts here, which may also catch one that a later "extruder" clears,
// - an Image Row bound to the walls or the solid infill; any mixed slot there counts here,
// - the whole region of a part, modifier or height range with "Override paint".
// Any of them prints a filament besides the paint, so the object is judged on all of its filaments as before.
static bool paint_replaces_every_feature_filament(const PrintRegionConfig &default_region_config, const ModelObject &mo,
                                                  const MixedFilamentManager &mixed_mgr, size_t num_physical, size_t num_filaments)
{
    const auto sets_sparse_infill_filament = [](const DynamicPrintConfig &config) {
        const auto *opt = config.opt<ConfigOptionInt>("sparse_infill_filament");
        return opt != nullptr && opt->value > 0;
    };
    // Edge's process default is filament 1, so a process value of 1 is not an explicit choice.
    bool explicit_sparse_infill = default_region_config.sparse_infill_filament.value > 1 || sets_sparse_infill_filament(mo.config.get());
    for (const ModelVolume *volume : mo.volumes) {
        explicit_sparse_infill = explicit_sparse_infill || sets_sparse_infill_filament(volume->config.get());
        if (! volume->material_id().empty() && volume->material() != nullptr)
            explicit_sparse_infill = explicit_sparse_infill || sets_sparse_infill_filament(volume->material()->config.get());
    }
    for (const auto &[range, range_config] : mo.layer_config_ranges)
        explicit_sparse_infill = explicit_sparse_infill || sets_sparse_infill_filament(range_config.get());

    const auto paint_replaces = [&](const PrintRegionConfig &config) {
        if (config.override_paint.value)
            return false;
        if (config.ironing_type.value != IroningType::NoIroning && config.ironing_filament.value > 0)
            return false;
        for (int id : { config.wall_filament.value, config.outer_wall_filament.value, config.solid_infill_filament.value })
            if (id > 0 && mixed_mgr.is_mixed(unsigned(id), num_physical))
                return false;
        return ! (config.sparse_infill_density.value > 0 && explicit_sparse_infill);
    };
    // The same region configs update_shrinkage_compensation() reads: every part, alone and in every height range,
    // and every modifier over each of those.
    std::vector<const ModelVolume*> modifiers;
    std::copy_if(mo.volumes.begin(), mo.volumes.end(), std::back_inserter(modifiers), [](const ModelVolume *mv) { return mv->is_modifier(); });
    for (const ModelVolume *part : mo.volumes) {
        if (! part->is_model_part())
            continue;
        std::vector<PrintRegionConfig> parents { region_config_from_model_volume(default_region_config, nullptr, *part, num_filaments) };
        for (const auto &[range, range_config] : mo.layer_config_ranges)
            parents.emplace_back(region_config_from_model_volume(default_region_config, &range_config.get(), *part, num_filaments));
        for (const PrintRegionConfig &parent : parents) {
            if (! paint_replaces(parent))
                return false;
            for (const ModelVolume *modifier : modifiers)
                if (! paint_replaces(region_config_from_model_volume(parent, nullptr, *modifier, num_filaments)))
                    return false;
        }
    }
    return true;
}

// Orca #18065: painted all over, the object prints only its painted filaments, unless the paint is limited to a
// band and the rest is filled with its own filament. Appends the 0-based painted ids, mixed slots unexpanded, and
// returns true then; returns false and appends nothing otherwise.
// Edge: the band is a bounded paint_depth_mode (mmu_segmented_region_max_width is only migrated on load), refused
// with beam interlocking too, since a bounded depth also keeps the sparse infill on the object's filament. Painting
// that slicing ignores (one physical filament, a painted state past the filament count) returns false, and so does
// a feature that keeps a filament of its own over the paint (paint_replaces_every_feature_filament()), and so does
// paint with more than one painted state.
bool Print::append_painted_everywhere_extruders(const PrintObjectConfig &config, const ModelObject &mo, std::vector<unsigned int> &extruders) const
{
    const size_t num_physical  = m_config.filament_diameter.size();
    const size_t num_filaments = m_mixed_filament_mgr.total_filaments(num_physical);
    if (m_print_mode.forced() || num_physical < 2 || config.paint_depth_mode.value != pdmUnlimited ||
        ! std::all_of(mo.volumes.begin(), mo.volumes.end(), [](const ModelVolume *volume) {
            return !volume->is_model_part() || volume->is_mm_painted_everywhere();
        }))
        return false;
    std::vector<unsigned int> painted;
    for (const ModelVolume *volume : mo.volumes)
        if (volume->is_model_part())
            for (size_t filament_id : volume->get_extruders_from_multi_material_painting()) {
                if (filament_id >= num_filaments)
                    return false;
                painted.push_back(static_cast<unsigned int>(filament_id));
            }
    // Edge: only one painted state (a mixed slot counts as one). Painted with two or more, the object stays judged on
    // its own filament too, so its shrinkage is as before; spiral vase refuses two filaments either way.
    sort_remove_duplicates(painted);
    if (painted.size() != 1 || ! paint_replaces_every_feature_filament(m_default_region_config, mo, m_mixed_filament_mgr, num_physical, num_filaments))
        return false;
    append(extruders, painted);
    return true;
}

// returns 0-based indices of used extruders
std::vector<unsigned int> Print::support_material_extruders() const
{
    // EdgeSlicer print modes: the supports print with the one forced filament too.
    if (m_print_mode.forced()) {
        const bool any_support = std::any_of(m_objects.begin(), m_objects.end(), [](const PrintObject *object) {
            return object->has_support_material() || object->has_support_addons(); });
        return any_support ? std::vector<unsigned int>{ unsigned(m_print_mode.filament) } : std::vector<unsigned int>{};
    }
    std::vector<unsigned int> extruders;
    bool support_uses_current_extruder = false;
    // Bound by physical + mixed virtual count so a mixed support filament is not
    // clamped to 0 before expand_0based_extruder_ids resolves it.
    auto num_physical  = (unsigned int)m_config.filament_diameter.size();
    auto num_extruders = (unsigned int)m_mixed_filament_mgr.total_filaments(num_physical);

    for (PrintObject *object : m_objects) {
        // Support groups: a filament only a group's interface prints with is used too. Without it a
        // group-only filament (a PETG interface under a PLA object) was missing from extruders(), so
        // the tower footprint, the multi-filament checks and the filament map never saw it.
        if (object->has_support_material())
            append(extruders, object->support_group_interface_extruders_in_range(num_extruders));
        if (object->has_support_material() && append_support_extruders(object->config(), num_extruders, extruders))
            support_uses_current_extruder = true;
        else if (object->has_support_addons()) {
            // Side stabilizers or support fins without supports: they print with the support filament,
            // never the interface filament.
            if (object->config().support_filament == 0)
                support_uses_current_extruder = true;
            else {
                unsigned int i = (unsigned int)object->config().support_filament - 1;
                extruders.emplace_back((i >= num_extruders) ? 0 : i);
            }
        }
    }

    if (support_uses_current_extruder)
        // Add all object extruders to the support extruders as it is not know which one will be used to print supports.
        append(extruders, this->object_extruders());

    sort_remove_duplicates(extruders);
    m_mixed_filament_mgr.expand_0based_extruder_ids(extruders, m_config.filament_diameter.size());
    return extruders;
}

// Appends 0-based indices of the support and support interface filaments of an object printing support material.
// Returns true if support or support interface is printed with the filament of the object.
bool Print::append_support_extruders(const PrintObjectConfig &config, unsigned int num_extruders, std::vector<unsigned int> &extruders)
{
    bool uses_current_extruder = false;
    assert(config.support_filament >= 0);
    if (config.support_filament == 0)
        uses_current_extruder = true;
    else {
        unsigned int i = (unsigned int)config.support_filament - 1;
        extruders.emplace_back((i >= num_extruders) ? 0 : i);
    }
    assert(config.support_interface_filament >= 0);
    if (config.support_interface_filament == 0)
        uses_current_extruder = true;
    else {
        unsigned int i = (unsigned int)config.support_interface_filament - 1;
        extruders.emplace_back((i >= num_extruders) ? 0 : i);
    }
    return uses_current_extruder;
}

// returns 0-based indices of used extruders
std::vector<unsigned int> Print::extruders(bool conside_custom_gcode, bool include_brim_filaments) const
{
    // EdgeSlicer print modes: Single / Copy / Mirror use one filament: no tool change, brim filament or tower filament.
    if (m_print_mode.forced())
        return { unsigned(m_print_mode.filament) };
    std::vector<unsigned int> extruders = this->object_extruders();
    append(extruders, this->support_material_extruders());
    // Orca #17655: a chosen brim filament prints the brim even when nothing else on the plate uses it.
    if (include_brim_filaments)
        this->append_brim_filament_extruders(extruders);

    if (conside_custom_gcode)
        this->append_tool_change_extruders(extruders);
    // The supports list the object filaments again. Count each one once for the wipe tower filament.
    sort_remove_duplicates(extruders);
    this->append_wipe_tower_extruder(extruders);
    sort_remove_duplicates(extruders);
    m_mixed_filament_mgr.expand_0based_extruder_ids(extruders, m_config.filament_diameter.size());
    return extruders;
}

// Appends 0-based indices of the filaments the tool changes of the current plate switch to.
void Print::append_tool_change_extruders(std::vector<unsigned int> &extruders) const
{
    //BBS
    const size_t num_physical = m_config.filament_colour.size();
    const size_t num_filaments = m_mixed_filament_mgr.total_filaments(num_physical);
    if (m_model.plates_custom_gcodes.find(m_model.curr_plate_index) != m_model.plates_custom_gcodes.end()) {
        for (auto item : m_model.plates_custom_gcodes.at(m_model.curr_plate_index).gcodes) {
            if (item.type == CustomGCode::Type::ToolChange && item.extruder <= int(num_filaments))
                extruders.push_back((unsigned int)(item.extruder - 1));
        }
    }
}

// Orca #17655: appends the 0-based chosen brim filament (brim_filament_id > 0) of every object that prints a brim.
void Print::append_brim_filament_extruders(std::vector<unsigned int> &extruders) const
{
    const size_t num_physical = m_config.filament_diameter.size();
    for (const PrintObject *object : m_objects) {
        const int brim_filament = object->config().brim_filament_id.value;
        if (brim_filament > 0 && size_t(brim_filament) <= num_physical && object->has_brim())
            extruders.push_back(unsigned(brim_filament - 1));
    }
}

void Print::append_wipe_tower_extruder(std::vector<unsigned int> &extruders) const
{
    // The wipe tower extruder can also be set. When the wipe tower is enabled and it will be generated,
    // append its extruder into the list too.
    if (has_wipe_tower() && config().wipe_tower_filament != 0 && extruders.size() > 1) {
        // wipe_tower_filament is 1-based and indexes filaments, not nozzles. A
        // single-nozzle MMU plate (or fewer nozzles than filaments) used to trip
        // this from apply() in MSVC Debug.
        assert(config().wipe_tower_filament > 0 && config().wipe_tower_filament <= int(config().filament_diameter.size()));
        extruders.emplace_back(config().wipe_tower_filament - 1); // the config value is 1-based
    }
}

void Print::filament_rule_mismatch_flags(NozzleFilamentRuleMismatch& out_nozzle_mismatch,
                                         bool& out_gesp,
                                         bool& out_pei_not_pla,
                                         bool& out_pei_tpu,
                                         const PresetBundle* preset_bundle) const
{
    FilamentHotBedNozzleRules::singleton().ensure_loaded();
    const std::vector<unsigned int> used = extruders(true);
    FilamentHotBedNozzleRules&      rules = FilamentHotBedNozzleRules::singleton();
    out_nozzle_mismatch = NozzleFilamentRuleMismatch{};
    rules.evaluate_nozzle_filament_mismatch_detail(m_config, used, preset_bundle, out_nozzle_mismatch);

    out_gesp   = rules.evaluate_graphic_effect_bed_filament_mismatch(m_config, used);

    out_pei_tpu     = rules.evaluate_pei_bed_filament_mismatch_tpu(m_config, used);
    out_pei_not_pla = rules.evaluate_pei_bed_filament_mismatch_not_pla(m_config, used);
}

unsigned int Print::num_object_instances() const
{
	unsigned int instances = 0;
    for (const PrintObject *print_object : m_objects)
        instances += (unsigned int)print_object->instances().size();
    return instances;
}

// Mixed-layer-height band merge (BambuStudio v02.09.01.70 Print::uses_multiple_nozzle_diameters()).
//
// Bambu gates this on its project-only multi_nozzle_diameter_mode key and then on the real filament-to-nozzle
// set. Edge has no such key and, per Lance's decision, deliberately does not get one: there is no config flag
// and no UI toggle, so this is purely mixed-diameter detection and it is the ONLY gate on the band merge.
//
// Two more Bambu clauses are dropped, both because Edge has no counterpart for Bambu's layer-grid nozzle:
//   * m_single_diameter_layering_nozzle - Bambu short-circuits a single-diameter plate at that nozzle's band
//     height. Edge has no such member (and no such step), so there is nothing to short-circuit on.
//   * the "one coarse filament over the finer grid anchor" clause. In Bambu the anchor is the preset's
//     layer-grid nozzle (0.2 in multi-diameter mode), so a plate of all 0.4 nozzles still compares 0.4 > 0.2
//     and merges. Edge has no separate grid nozzle: SlicingParameters::create_from_config sets layer_height
//     from the user's object_config.layer_height, and adaptive_band_reference_nozzle() returns the smallest
//     nonzero diameter over the very list handed to it. "Some filament uses a nozzle larger than D" is then
//     false by construction, whatever layer_height the user set, so keeping the clause would be dead code.
//
// Filaments are collected from print regions and object configs only. This is queried from inside the
// per-object slicing steps, and support generation runs them in parallel, while Print::extruders() reaches
// into the model volumes and updates their lazy paint caches on the way.
void Print::used_printing_filaments(std::vector<unsigned int> &filaments) const
{
    filaments.clear();
    for (const PrintRegion *region : m_print_regions)
        region->collect_object_printing_extruders(*this, filaments);
    for (const PrintObject *object : m_objects)
        if (object->has_support_material()) {
            // A "don't care" support filament prints with one of the filaments collected above.
            if (object->config().support_filament > 0)
                filaments.emplace_back((unsigned int) object->config().support_filament - 1);
            if (object->config().support_interface_filament > 0)
                filaments.emplace_back((unsigned int) object->config().support_interface_filament - 1);
        }
    sort_remove_duplicates(filaments);
    // Mixed virtual filaments are recorded as their physical components; expand so a mixed filament printed
    // through two different nozzles is seen as two diameters. Same expansion Print::extruders() applies.
    m_mixed_filament_mgr.expand_0based_extruder_ids(filaments, m_config.filament_diameter.size());
    sort_remove_duplicates(filaments);
}

bool Print::uses_multiple_nozzle_diameters() const
{
    std::vector<unsigned int> filaments;
    this->used_printing_filaments(filaments);
    return has_multiple_used_nozzle_diameters(m_config, filaments);
}

double Print::max_allowed_layer_height() const
{
    double nozzle_diameter_max = 0.;
    for (unsigned int extruder_id : this->extruders())
        nozzle_diameter_max = std::max(nozzle_diameter_max, nozzle_diameter_for_filament(m_config, extruder_id + 1));
    return nozzle_diameter_max;
}

std::vector<ObjectID> Print::print_object_ids() const
{
    std::vector<ObjectID> out;
    // Reserve one more for the caller to append the ID of the Print itself.
    out.reserve(m_objects.size() + 1);
    for (const PrintObject *print_object : m_objects)
        out.emplace_back(print_object->id());
    return out;
}

bool Print::has_infinite_skirt() const
{
    // Orca: unclear why (m_config.ooze_prevention && this->extruders().size() > 1) logic is here, removed.
    // return (m_config.draft_shield == dsEnabled && m_config.skirt_loops > 0) || (m_config.ooze_prevention && this->extruders().size() > 1);

    return (m_config.draft_shield == dsEnabled && m_config.skirt_loops > 0);
}

bool Print::has_skirt() const
{
    return (m_config.skirt_height > 0);
}

bool Print::has_brim() const
{
    return std::any_of(m_objects.begin(), m_objects.end(), [](PrintObject *object) { return object->has_brim(); });
}

//BBS
std::vector<size_t> Print::layers_sorted_for_object(float start, float end, std::vector<LayerPtrs> &layers_of_objects, std::vector<BoundingBox> &boundingBox_for_objects, VecOfPoints &objects_instances_shift)
{
    std::vector<size_t> idx_of_object_sorted;
    size_t              idx = 0;
    for (const auto &object : m_objects) {
        idx_of_object_sorted.push_back(idx++);
        object->get_certain_layers(start, end, layers_of_objects, boundingBox_for_objects);
    }
    std::sort(idx_of_object_sorted.begin(), idx_of_object_sorted.end(),
              [boundingBox_for_objects](auto left, auto right) { return boundingBox_for_objects[left].area() > boundingBox_for_objects[right].area(); });

    objects_instances_shift.clear();
    objects_instances_shift.reserve(m_objects.size());
    for (const auto& object : m_objects)
        objects_instances_shift.emplace_back(object->get_instances_shift_without_plate_offset());

    return idx_of_object_sorted;
};

static Polygon object_tower_unit(const Polygon &copy_hull, const Polygon &tower);

StringObjectException Print::sequential_print_clearance_valid(const Print &print, Polygons *polygons, std::vector<std::pair<Polygon, float>>* height_polygons,
                                                              StringObjectException *rod_warning)
{
    // Per-object prime towers: a copy and its planned tower are one clearance unit for every rule below (design 2.5).
    // Empty unless prime_tower_per_object asks for towers on this plate.
    const ObjectTowerPlan tower_plan = print.object_tower_mode() ? print.plan_object_towers() : ObjectTowerPlan();
    if (rod_warning != nullptr)
        *rod_warning = StringObjectException();
    StringObjectException single_object_exception;
    const auto& print_config = print.config();
    Polygons exclude_polys = get_bed_excluded_area(print_config);
    const Vec3d print_origin = print.get_plate_origin();
    std::for_each(exclude_polys.begin(), exclude_polys.end(),
                  [&print_origin](Polygon& p) { p.translate(scale_(print_origin.x()), scale_(print_origin.y())); });

    struct print_instance_info
    {
        const PrintInstance *print_instance;
        BoundingBox    bounding_box;
        Polygon        hull_polygon;
        // Place of the instance in print.model()'s object and instance lists. Copies of one object get
        // one PrintObject per distinct transformation, so print.objects() does not list them in order.
        std::pair<int, int>  model_position;
        double         arrange_score;
        double               height; // top above the bed, raft included (PrintObject::print_z_max)
        // Y extent (scaled) of the geometry that reaches above extruder_clearance_height_to_rod.
        // The X rod sits that far above the nozzle and spans the whole X axis, so this is the only
        // part of an already-printed instance it can collide with while a later instance prints.
        bool                 has_above_rod   = false;
        coord_t              above_rod_min_y = 0;
        coord_t              above_rod_max_y = 0;
        // The instance's own footprint, not grown by the clearance (bounding_box above is).
        BoundingBox          footprint;
    };
    // ORCA: Y extent of an instance's geometry above the rod height, in the same coordinates as the
    // bounding boxes below. Conservative: any triangle with a vertex above the rod contributes all
    // three of its vertices. Modifiers, blockers and negative volumes are not printed and are skipped.
    const double rod_height = print.config().extruder_clearance_height_to_rod.value;
    auto above_rod_y_range = [rod_height](const PrintInstance &instance, coord_t &min_y, coord_t &max_y) -> bool {
        // Skip the mesh walk for the common case of an object whose top, raft included, doesn't reach the rod.
        if (instance.print_object->print_z_max() <= scale_(rod_height))
            return false;
        // Mesh Z this far below the rod prints above it once the raft lifts the object.
        const double rod_z = rod_height - instance.print_object->slicing_parameters().object_print_z_min;
        double ymin = std::numeric_limits<double>::max();
        double ymax = std::numeric_limits<double>::lowest();
        bool   any  = false;
        const Transform3d inst_trafo = instance.model_instance->get_transformation().get_matrix();
        for (const ModelVolume *volume : instance.print_object->model_object()->volumes) {
            if (!volume->is_model_part())
                continue;
            const Transform3d           trafo = inst_trafo * volume->get_transformation().get_matrix();
            const indexed_triangle_set &its   = volume->mesh().its;
            std::vector<double> ys(its.vertices.size()), zs(its.vertices.size());
            for (size_t i = 0; i < its.vertices.size(); ++i) {
                const Vec3d p = trafo * its.vertices[i].cast<double>();
                ys[i] = p.y();
                zs[i] = p.z();
            }
            for (const auto &f : its.indices) {
                if (zs[f(0)] <= rod_z && zs[f(1)] <= rod_z && zs[f(2)] <= rod_z)
                    continue;
                for (int j = 0; j < 3; ++j) {
                    ymin = std::min(ymin, ys[f(j)]);
                    ymax = std::max(ymax, ys[f(j)]);
                }
                any = true;
            }
        }
        if (any) {
            min_y = scaled<coord_t>(ymin);
            max_y = scaled<coord_t>(ymax);
        }
        return any;
    };
    // Place of an instance in print.model()'s object and instance lists, which is the order the user
    // sees in the object list. print.objects() groups the copies of one object by transformation, so
    // it cannot be used for this (OrcaSlicer #17286).
    auto model_position_of = [](const Model &model, const ModelInstance *instance) {
        const ModelObject *object = instance->get_object();
        int object_index = -1;
        for (int index = 0; index < int(model.objects.size()); index++)
            if (model.objects[index] == object) {
                object_index = index;
                break;
            }
        int instance_index = -1;
        for (int index = 0; index < int(object->instances.size()); index++)
            if (object->instances[index] == instance) {
                instance_index = index;
                break;
            }
        return std::make_pair(object_index, instance_index);
    };

    auto [object_skirt_offset, _] = print.object_skirt_offset();
    std::vector<struct print_instance_info> print_instance_with_bounding_box;
    {
        // sequential_print_horizontal_clearance_valid
        Polygons convex_hulls_other;
        if (polygons != nullptr)
            polygons->clear();
        std::vector<size_t> intersecting_idxs;

        // Shrink the clearance radius a tiny bit, so that if the object arrangement algorithm placed the objects
        // exactly by satisfying it, this test will not trigger collision. Bambu Lab printers use Bambu
        // Studio's extruder_clearance_max_radius (sequential_clearance_radius).
        float obj_distance = print.is_all_objects_are_short() ? scale_(std::max(0.5f * MAX_OUTER_NOZZLE_DIAMETER, object_skirt_offset) - 0.1) : scale_(0.5 * sequential_clearance_radius(print.config()) + object_skirt_offset - 0.1);

        for (const PrintObject *print_object : print.objects()) {
            assert(! print_object->model_object()->instances.empty());
            assert(! print_object->instances().empty());
            // Orca #12122: build the convex hull of each instance from its own transform, so instances that
            // differ in rotation, scale or mirror are checked against their real outline.
            // Now we check that no instance of convex_hull intersects any of the previously checked object instances.
            for (const PrintInstance &instance : print_object->instances()) {
                // FIXME: Arrangement has different parameters for offsetting (jtMiter, limit 2)
                // which causes that the warning will be showed after arrangement with the
                // appropriate object distance. Even if I set this to jtMiter the warning still shows up.
                Polygon convex_hull0 = print_object->model_object()->convex_hull_2d(Geometry::assemble_transform(
                    { 0.0, 0.0, instance.model_instance->get_offset().z() }, instance.model_instance->get_rotation(),
                    instance.model_instance->get_scaling_factor(), instance.model_instance->get_mirror()));
                Polygon convex_hull_no_offset = convex_hull0, convex_hull;
                auto tmp = offset(convex_hull_no_offset, obj_distance, jtRound, scale_(0.1));
                if (!tmp.empty()) { // tmp may be empty due to clipper's bug, see STUDIO-2452
                    convex_hull = tmp.front();
                    // instance.shift is a position of a centered object, while model object may not be centered.
                    // Convert the shift from the PrintObject's coordinates into ModelObject's coordinates by removing the centering offset.
                    convex_hull.translate(instance.shift - print_object->center_offset());
                }
                convex_hull_no_offset.translate(instance.shift - print_object->center_offset());
                const ObjectTowerPlacement *unit_tower = tower_plan.find(&instance);
                if (unit_tower != nullptr && !unit_tower->placed)
                    unit_tower = nullptr;
                if (unit_tower != nullptr) {
                    convex_hull_no_offset = object_tower_unit(convex_hull_no_offset, unit_tower->outline);
                    if (Polygons grown = offset(convex_hull_no_offset, obj_distance, jtRound, scale_(0.1)); !grown.empty())
                        convex_hull = grown.front();
                }
                //juedge the exclude area
                if (!intersection(exclude_polys, convex_hull_no_offset).empty()) {
                    if (single_object_exception.string.empty()) {
                        single_object_exception.string = (boost::format(L("%1% is too close to exclusion area, there may be collisions when printing.")) %instance.model_instance->get_object()->name).str();
                        // ORCA #12122: name the ModelInstance so "Jump to" selects that instance
                        single_object_exception.object = instance.model_instance;
                    }
                    else {
                        single_object_exception.string += "\n"+(boost::format(L("%1% is too close to exclusion area, there may be collisions when printing.")) %instance.model_instance->get_object()->name).str();
                        single_object_exception.object = nullptr;
                    }
                    //if (polygons) {
                    //    intersecting_idxs.emplace_back(convex_hulls_other.size());
                    //}
                }

                // if output needed, collect indices (inside convex_hulls_other) of intersecting hulls
                for (size_t i = 0; i < convex_hulls_other.size(); ++i) {
                    if (! intersection(convex_hulls_other[i], convex_hull).empty()) {
                        bool has_exception = false;
                        if (single_object_exception.string.empty()) {
                            single_object_exception.string = (boost::format(L("%1% is too close to others, and collisions may be caused.")) %instance.model_instance->get_object()->name).str();
                            single_object_exception.object = instance.model_instance;
                            has_exception                  = true;
                        }
                        else {
                            single_object_exception.string += "\n"+(boost::format(L("%1% is too close to others, and collisions may be caused.")) %instance.model_instance->get_object()->name).str();
                            // ORCA #12122: keep the first instance so the jump still works
                            has_exception                  = true;
                        }

                        if (polygons) {
                            intersecting_idxs.emplace_back(i);
                            intersecting_idxs.emplace_back(convex_hulls_other.size());
                        }

                        if (has_exception) break;
                    }
                }
                struct print_instance_info print_info {&instance, convex_hull.bounding_box(), convex_hull};
                print_info.height = instance.print_object->print_z_max();
                print_info.model_position = model_position_of(print.model(), instance.model_instance);
                print_info.has_above_rod = above_rod_y_range(instance, print_info.above_rod_min_y, print_info.above_rod_max_y);
                if (unit_tower != nullptr && print_info.has_above_rod) {
                    // The tower is never taller than its copy, but stands in front of or behind it: count its Y extent too.
                    const BoundingBox tb = get_extents(unit_tower->outline);
                    print_info.above_rod_min_y = std::min(print_info.above_rod_min_y, tb.min.y());
                    print_info.above_rod_max_y = std::max(print_info.above_rod_max_y, tb.max.y());
                }
                print_info.footprint = convex_hull_no_offset.bounding_box();
                print_instance_with_bounding_box.push_back(std::move(print_info));
                convex_hulls_other.emplace_back(std::move(convex_hull));
            }
        }
        if (!intersecting_idxs.empty()) {
            // use collected indices (inside convex_hulls_other) to update output
            std::sort(intersecting_idxs.begin(), intersecting_idxs.end());
            intersecting_idxs.erase(std::unique(intersecting_idxs.begin(), intersecting_idxs.end()), intersecting_idxs.end());
            for (size_t i : intersecting_idxs) {
                polygons->emplace_back(std::move(convex_hulls_other[i]));
            }
        }
    }

    // calc sort order
    double hc1              = scale_(print.config().extruder_clearance_height_to_lid); // height to lid
    double hc2              = scale_(print.config().extruder_clearance_height_to_rod); // height to rod
    double printable_height = scale_(print.config().printable_height);

    // ORCA: The previous approach here either trusted the raw object-list order verbatim
    // (which made "X is too tall, and collisions will be caused" a matter of luck depending on
    // which order objects happen to be declared in the file) or used a score-propagation
    // heuristic that wasn't guaranteed to converge and has been disabled since it was written.
    //
    // Only the *last*-printed instance gets the full printable_height allowance below; every
    // earlier instance is capped at extruder_clearance_height_to_lid (hc1), or the stricter
    // extruder_clearance_height_to_rod (hc2) if some instance printed after it overlaps it in Y.
    // That means: at most one instance may need the "last slot" (height > hc1), and among the
    // rest we need an order where an instance that reaches above hc2 is scheduled after every
    // instance whose footprint overlaps that above-the-rod part in Y. That's a topological sort over
    // a "must print before" constraint graph, not a fixed rule about list position.
    //
    // If a valid order exists we use it; if it doesn't (a genuine, unavoidable collision), we
    // fall back to the previous object-list order so the vertical-clearance check right below
    // this block still fires the same descriptive error it always has.
    {
        const size_t n = print_instance_with_bounding_box.size();

        // Order by place in the model's object and instance lists. Copies of one object share an object
        // index, and print.objects() lists them grouped by transformation, so the instance index is what
        // keeps them in their list order. No key repeats, so the sort does not depend on being stable.
        std::vector<size_t> fallback_order(n);
        for (size_t i = 0; i < n; ++i) fallback_order[i] = i;
        std::sort(fallback_order.begin(), fallback_order.end(), [&](size_t l, size_t r) {
            return print_instance_with_bounding_box[l].model_position < print_instance_with_bounding_box[r].model_position;
        });

        std::vector<size_t> list_position(n);
        for (size_t k = 0; k < n; ++k)
            list_position[fallback_order[k]] = k;
        auto by_list_position = [&list_position](size_t l, size_t r) { return list_position[l] < list_position[r]; };

        // Mirrors the vertical-clearance check below: only the part of the potentially-too-tall
        // instance that reaches above the rod can be hit, so that Y extent (shrunk by the same
        // 0.1 mm tolerance the footprint test uses) is tested against the other instance's
        // inflated footprint, i.e. everywhere the nozzle can be while that instance prints.
        auto overlaps_in_y = [&](size_t tall_idx, size_t other_idx) {
            const auto &A = print_instance_with_bounding_box[tall_idx];
            if (!A.has_above_rod)
                return false;
            auto &bbB = print_instance_with_bounding_box[other_idx].bounding_box;
            const coord_t tol = scaled<coord_t>(0.1);
            auto  inter_min = std::max(A.above_rod_min_y + tol, bbB.min.y());
            auto  inter_max = std::min(A.above_rod_max_y - tol, bbB.max.y());
            return inter_max - inter_min > 0;
        };

        std::vector<size_t> must_be_last;
        for (size_t i = 0; i < n; ++i)
            if (print_instance_with_bounding_box[i].height > hc1)
                must_be_last.push_back(i);

        bool solved = false;
        std::vector<size_t> solved_order;

        if (must_be_last.size() <= 1) {
            size_t last_idx = must_be_last.empty() ? size_t(-1) : must_be_last.front();

            // Edge b -> a means "b must be scheduled before a".
            std::vector<std::vector<size_t>> adj(n);
            std::vector<int> indegree(n, 0);
            bool infeasible = false;
            for (size_t a = 0; a < n && !infeasible; ++a) {
                if (a == last_idx) continue;
                if (!print_instance_with_bounding_box[a].has_above_rod) continue; // nothing reaches the rod: no constraint
                for (size_t b = 0; b < n; ++b) {
                    if (b == a) continue;
                    if (!overlaps_in_y(a, b)) continue;
                    if (b == last_idx) {
                        // 'a' can't tolerate the last-placed instance printing after it while
                        // overlapping it, and the last instance can't be moved earlier by
                        // definition (nothing else may be scheduled after it) -> unsolvable.
                        infeasible = true;
                        break;
                    }
                    adj[b].push_back(a);
                    indegree[a]++;
                }
            }

            if (!infeasible) {
                // Kahn's algorithm; ties are broken by place in the list so the result is
                // the minimal perturbation of the incoming order, not an arbitrary one.
                std::vector<size_t> ready;
                for (size_t i = 0; i < n; ++i)
                    if (i != last_idx && indegree[i] == 0)
                        ready.push_back(i);
                std::sort(ready.begin(), ready.end(), by_list_position);

                std::vector<size_t> order;
                order.reserve(n);
                while (!ready.empty()) {
                    size_t cur = ready.front();
                    ready.erase(ready.begin());
                    order.push_back(cur);
                    for (size_t nxt : adj[cur]) {
                        if (--indegree[nxt] == 0) {
                            auto pos = std::upper_bound(ready.begin(), ready.end(), nxt, by_list_position);
                            ready.insert(pos, nxt);
                        }
                    }
                }

                if (last_idx != size_t(-1))
                    order.push_back(last_idx);

                if (order.size() == n) {
                    solved = true;
                    solved_order = std::move(order);
                }
                // else: a cycle among mutually Y-overlapping, over-hc2 instances -> genuinely
                // unsolvable; fall through to the fallback order below.
            }
        }
        // else: more than one instance requires the single "last" slot -> genuinely unsolvable.

        {
            std::vector<print_instance_info> reordered;
            reordered.reserve(n);
            for (size_t idx : (solved ? solved_order : fallback_order))
                reordered.emplace_back(print_instance_with_bounding_box[idx]);
            print_instance_with_bounding_box = std::move(reordered);
        }

        for (auto &inst : print_instance_with_bounding_box)
            BOOST_LOG_TRIVIAL(debug) << "after sequential-print ordering, print_instance "
                                     << inst.print_instance->model_instance->get_object()->name
                                     << ", model_position: " << inst.model_position.first << "/" << inst.model_position.second
                                     << ", height: " << inst.height
                                     << (solved ? " [reordered for clearance]" : " [object-list order]");
    }
    // sequential_print_vertical_clearance_valid
    {
        // Ignore the last instance printed.
        //print_instance_with_bounding_box.pop_back();
        /*bool has_interlaced_objects = false;
        for (int k = 0; k < print_instance_count; k++)
        {
            auto inst = print_instance_with_bounding_box[k].print_instance;
            auto bbox = print_instance_with_bounding_box[k].bounding_box;
            auto iy1 = bbox.min.y();
            auto iy2 = bbox.max.y();

            for (int i = 0; i < k; i++)
            {
                auto& p = print_instance_with_bounding_box[i].print_instance;
                auto bbox2 = print_instance_with_bounding_box[i].bounding_box;
                auto py1 = bbox2.min.y();
                auto py2 = bbox2.max.y();
                auto inter_min = std::max(iy1, py1); // min y of intersection
                auto inter_max = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
                if (inter_max - inter_min > 0) {
                    has_interlaced_objects = true;
                    break;
                }
            }
            if (has_interlaced_objects)
                break;
        }*/

        // if objects are not overlapped on y-axis, they will not collide even if they are taller than extruder_clearance_height_to_rod
        int print_instance_count = print_instance_with_bounding_box.size();
        std::map<const PrintInstance*, std::pair<Polygon, float>> too_tall_instances;
        for (int k = 0; k < print_instance_count; k++)
        {
            auto inst = print_instance_with_bounding_box[k].print_instance;
            // 只需要考虑喷嘴到滑杆的偏移量，这个比整个工具头的碰撞半径要小得多
            // Only the offset from the nozzle to the slide bar needs to be considered, which is much smaller than the collision radius of the entire tool head.
            // ORCA: and only the part of this instance that reaches above the rod can be hit by it while
            // a later instance prints, so that is the Y extent to test (see above_rod_y_range).
            const auto &info_k = print_instance_with_bounding_box[k];
            const coord_t iy1 = info_k.above_rod_min_y + scaled<coord_t>(0.1);
            const coord_t iy2 = info_k.above_rod_max_y - scaled<coord_t>(0.1);
            (const_cast<ModelInstance*>(inst->model_instance))->arrange_order = k+1;
            double height = (k == (print_instance_count - 1))?printable_height:hc1;
            /*if (has_interlaced_objects) {
                if ((k < (print_instance_count - 1)) && (inst->print_object->height() > hc2)) {
                    too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(hc2));
                }
            }
            else {
                if ((k < (print_instance_count - 1)) && (inst->print_object->height() > hc1)) {
                    too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(hc1));
                }
            }*/

            for (int i = k+1; info_k.has_above_rod && i < print_instance_count; i++)
            {
                auto& p = print_instance_with_bounding_box[i].print_instance;
                auto bbox2 = print_instance_with_bounding_box[i].bounding_box;
                auto py1 = bbox2.min.y();
                auto py2 = bbox2.max.y();
                auto inter_min = std::max(iy1, py1); // min y of intersection
                auto inter_max = std::min(iy2, py2); // max y of intersection. length=max_y-min_y>0 means intersection exists
                if (inter_max - inter_min > 0) {
                    height = hc2;
                    break;
                }
            }
            if (height < info_k.height)
                too_tall_instances[inst] = std::make_pair(print_instance_with_bounding_box[k].hull_polygon, unscaled<double>(height));
        }

        if (too_tall_instances.size() > 0) {
            //return {, inst->model_instance->get_object()};
            for (auto& iter: too_tall_instances) {
                if (single_object_exception.string.empty()) {
                    single_object_exception.string = (boost::format(L("%1% is too tall, and collisions will be caused.")) %iter.first->model_instance->get_object()->name).str();
                    single_object_exception.object = iter.first->model_instance->get_object();
                }
                else {
                    single_object_exception.string += "\n" + (boost::format(L("%1% is too tall, and collisions will be caused.")) %iter.first->model_instance->get_object()->name).str();
                    single_object_exception.object = nullptr;
                }
                if (height_polygons)
                    height_polygons->emplace_back(std::move(iter.second));
            }
        }

        // EDGE: a warning, never a refusal, and it changes neither the order nor the G-code. Bambu Studio grows
        // every footprint by half of extruder_clearance_dist_to_rod, so it refuses an instance that reaches above
        // the rod when a later one is closer to it in Y than dist_to_rod (56.5 mm on the A1 / A2L). The test above
        // reaches only half the clearance radius plus the skirt (36.4 mm there). Between the two, warn: the part
        // above the rod (as above, shrunk by the same 0.1 mm) against the later instance's own footprint. Only on
        // i3 printers, whose gantry spans the bed at the rod height.
        if (rod_warning != nullptr && print.config().printer_structure.value == PrinterStructure::psI3) {
            const coord_t rod_reach = scaled<coord_t>(print.config().extruder_clearance_dist_to_rod.value);
            const coord_t tol       = scaled<coord_t>(0.1);
            for (int k = 0; k + 1 < print_instance_count; k++) {
                const auto &info_k = print_instance_with_bounding_box[k];
                if (!info_k.has_above_rod || too_tall_instances.count(info_k.print_instance) > 0)
                    continue;
                const coord_t iy1   = info_k.above_rod_min_y + tol - rod_reach;
                const coord_t iy2   = info_k.above_rod_max_y - tol + rod_reach;
                bool          close = false;
                for (int i = k + 1; i < print_instance_count && !close; i++) {
                    const BoundingBox &later = print_instance_with_bounding_box[i].footprint;
                    close = std::min(iy2, later.max.y()) - std::max(iy1, later.min.y()) > 0;
                }
                if (!close)
                    continue;
                const ModelObject *object = info_k.print_instance->model_instance->get_object();
                const std::string  text   = (boost::format(L("%1% is tall and close to an object printed after it. The printer's gantry may hit it. "
                                                               "Move them further apart, or print it last.")) % object->name).str();
                if (rod_warning->string.empty()) {
                    rod_warning->string = text;
                    rod_warning->object = object;
                } else {
                    rod_warning->string += "\n" + text;
                    rod_warning->object = nullptr;
                }
            }
        }
    }

    return single_object_exception;
}

// ---------------------------------------------------------------------------------------------
// Clearance rule for a prime tower compacted by wipe_tower_no_sparse_layers.
// Ported from BambuStudio / Orca #15485 and adapted to Edge: no wrapping-detection gate,
// no prime_tower_lift_height (z_hop alone bounds the spiral), and no WipeTowerData::bbx /
// rib_offset — the generated mesh bottom or width/depth estimate is used instead.
// ---------------------------------------------------------------------------------------------

double compacted_tower_footprint_padding(const PrintConfig &config, double brim_width)
{
    // The brim is deposited material like any other and reaches past the wall on the first layer, so
    // the sweeping rod has to clear it too.
    //
    // On top of it, two effects make a nominal outline fall short of the printed tower on its low
    // corner even though it overshoots by millimetres on the high one: the tower can be re-centred
    // once its first-layer wall is known, and the precise check hulls extrusion centre lines, so the
    // deposited material reaches half a line width further still. Allowing a line width per side
    // covers both, which is what keeps an estimated footprint enclosing the real one and the
    // pre-slice check stricter than the precise one.
    //
    // Bambu Studio 2.9.1: the side scrape prints nothing, but takes the nozzle outside the wall, so it enlarges the
    // space the tower needs just like the brim does.
    return std::max(0., brim_width) + 2. * config.nozzle_diameter.get_at(0) + prime_tower_side_scrape_margin(config);
}

Polygons compacted_wipe_tower_rings(const CompactedTowerZone &zone, bool any_body_tier)
{
    Polygons rings = zone.grown_nozzle;
    if (any_body_tier)
        append(rings, zone.grown_body);
    return rings;
}

CompactedTowerZone compacted_wipe_tower_zone(const PrintConfig &config, const Polygon &tower_footprint)
{
    CompactedTowerZone zone;
    if (tower_footprint.points.empty())
        return zone;

    // Spiral Z-hop at wipe-tower entry (the G3 Z I J that GCodeWriter emits for a SpiralLift) starts on
    // the tower outline at a low Z. The spiral centre sits one radius away from the start point, so the
    // circle reaches 2 * radius beyond the outline. radius = lift / (2*pi*atan(travel_slope)) is the
    // same formula GCodeWriter uses; both are per filament, so take the widest any filament can make.
    // travel_slope is set in degrees and GCodeWriter takes it in radians (Extruder::travel_slope()).
    double spiral_reach = 0.;
    for (size_t i = 0; i < config.z_hop.size(); ++i) {
        const double lift = std::min(double(config.z_hop.get_at(i)), 5.);
        if (lift < EPSILON)
            continue;
        const double slope = i < config.travel_slope.size() ? double(config.travel_slope.get_at(i)) : 0.;
        if (slope < EPSILON)
            continue;
        spiral_reach = std::max(spiral_reach, 2. * lift / (2. * PI * std::atan(Geometry::deg2rad(slope))));
    }

    // Working footprint = outline grown by the spiral envelope. All later clearance tests use this, so
    // a travel that leaves the deposited wall at low Z is still treated as part of the tower.
    zone.hull = tower_footprint;
    if (spiral_reach > EPSILON) {
        const Polygons grown = offset(tower_footprint, float(scale_(spiral_reach)), jtRound, scale_(0.1));
        if (! grown.empty())
            zone.hull = Geometry::convex_hull(grown);
    }

    // The rod sweeps the whole X axis, so its keep-out band is the tower's Y span widened by half
    // the nozzle-to-rod offset per side (the instance carries the other half).
    zone.bbox_rod = zone.hull.bounding_box();
    zone.bbox_rod.offset(scale_(config.extruder_clearance_dist_to_rod.value * 0.5));

    // Horizontal clearance, mirroring the sequential print check down to how the distance is split:
    // there each of the two object hulls grows by half of extruder_clearance_radius, so the two
    // outlines touch exactly when the objects are the full radius apart. Splitting it the same way
    // here (half on the tower, half on the instance in compacted_wipe_tower_clearance) states the
    // same criterion, and it is what lets the plater draw both outlines: they meet at the instant the
    // check trips, instead of one of them being already buried inside the other. The smaller
    // MAX_OUTER_NOZZLE_DIAMETER tier is the bare nozzle cone, the only part narrow enough to sit
    // beside an object rising less than nozzle_height. The 0.2 mm shaved off is the same rounding
    // slack the sequential check applies, 0.1 mm per side. Both rings are built here; which one a
    // given object is measured against depends on its own height and is decided in
    // compacted_wipe_tower_clearance().
    zone.body_radius  = sequential_clearance_radius(config); // Bambu Studio: extruder_clearance_max_radius
    zone.grown_body   = offset(zone.hull, float(scale_(compacted_tower_half_clearance(zone.body_radius))), jtRound, scale_(0.1));
    zone.grown_nozzle = offset(zone.hull, float(scale_(compacted_tower_half_clearance(MAX_OUTER_NOZZLE_DIAMETER))), jtRound, scale_(0.1));
    return zone;
}

CompactedTowerClearance compacted_wipe_tower_clearance(const PrintConfig &config, const CompactedTowerZone &zone,
                                                      const Polygon &inst_hull, double object_rise)
{
    BoundingBox inst_bbox = inst_hull.bounding_box();
    inst_bbox.offset(scale_(config.extruder_clearance_dist_to_rod.value * 0.5));

    // Only the Y span matters for the rod: it spans the whole X axis, so an object sharing the tower's
    // Y band passes under it however far apart the two are in X.
    const bool overlaps_in_y = std::min(inst_bbox.max.y(), zone.bbox_rod.max.y()) - std::max(inst_bbox.min.y(), zone.bbox_rod.min.y()) > 0;

    CompactedTowerClearance result;
    result.far_clearance = overlaps_in_y ? config.extruder_clearance_height_to_rod.value : config.extruder_clearance_height_to_lid.value;

    // The rod and the lid are the only obstacles once the object stands far enough away. Closer than
    // the toolhead radius it is the head body itself that hits the object, and it does so as soon as
    // the object rises past the nozzle cone, which is far below the rod.
    // The instance carries the other half of each clearance, the tower rings already hold the first
    // half; see compacted_wipe_tower_zone(). Both halves are needed for the verdict to mean
    // "a full radius apart", and drawing what is tested is what keeps the plater honest.
    //
    // Which tier applies is a property of this object alone: the head body sits above the nozzle cone,
    // so it cannot reach an object that stays below nozzle_height however close it stands, and however
    // tall the rest of the plate is.
    const bool object_is_short = object_rise <= double(config.nozzle_height.value) + EPSILON;
    result.body_clearance      = object_is_short ? double(MAX_OUTER_NOZZLE_DIAMETER) : zone.body_radius;

    const Polygons inst_near_nozzle = offset(inst_hull, float(scale_(compacted_tower_half_clearance(MAX_OUTER_NOZZLE_DIAMETER))), jtRound, scale_(0.1));
    const bool     near_nozzle      = ! intersection(zone.grown_nozzle, inst_near_nozzle).empty();
    result.near_body                = false;
    result.near_nozzle              = near_nozzle;
    if (! object_is_short) {
        const Polygons inst_near_body = offset(inst_hull, float(scale_(compacted_tower_half_clearance(zone.body_radius))), jtRound, scale_(0.1));
        result.near_body              = ! intersection(zone.grown_body, inst_near_body).empty();
    }

    result.allowed_rise = result.far_clearance;
    if (near_nozzle)
        result.allowed_rise = 0.;
    else if (result.near_body)
        result.allowed_rise = std::min(result.far_clearance, double(config.nozzle_height.value));
    return result;
}

static Polygon compacted_tower_print_instance_hull(const PrintObject &object, const PrintInstance &instance);

// Printed tower keep-out zone from the actual tool-change extrusions, the same hull both the
// no-sparse validator and the final-purge drop check measure objects against.
static CompactedTowerZone compacted_tower_zone_from_tool_changes(const Print &print)
{
    const PrintConfig &config = print.config();
    const std::vector<std::vector<WipeTower::ToolChangeResult>> &tool_changes = print.wipe_tower_data().tool_changes;
    if (tool_changes.empty())
        return CompactedTowerZone();

    const Eigen::Rotation2Dd wt_rot(Geometry::deg2rad(config.wipe_tower_rotation_angle.value));
    const Vec2d              wt_translate(config.wipe_tower_x.get_at(print.get_plate_index()) + print.get_plate_origin()(0),
                                          config.wipe_tower_y.get_at(print.get_plate_index()) + print.get_plate_origin()(1));
    auto to_bed = [&wt_rot, &wt_translate](const Vec2d &pt) {
        return Vec2d(wt_rot * pt + wt_translate);
    };

    Points tower_pts;
    for (const std::vector<WipeTower::ToolChangeResult> &layer : tool_changes) {
        if (layer.empty() || wipe_tower_layer_is_sparse(layer))
            continue;
        for (const WipeTower::ToolChangeResult &tcr : layer)
            for (size_t i = 0; i < tcr.extrusions.size(); ++i) {
                const WipeTower::Extrusion &e = tcr.extrusions[i];
                if (e.width == 0.f && (i + 1 == tcr.extrusions.size() || tcr.extrusions[i + 1].width == 0.f))
                    continue;
                const Vec2d p = to_bed(Vec2d(e.pos.x(), e.pos.y()));
                tower_pts.emplace_back(scale_(p.x()), scale_(p.y()));
            }
    }
    // Edge (nozzle-change run-in): GCode::append_tcr extrudes the run-in line from outside the wall, so its start is
    // part of the printed tower too.
    for (const std::vector<WipeTower::ToolChangeResult> &layer : tool_changes) {
        if (layer.empty() || wipe_tower_layer_is_sparse(layer))
            continue;
        for (const WipeTower::ToolChangeResult &tcr : layer)
            if (tcr.entry_run_in) {
                const Vec2d p = to_bed(Vec2d(tcr.run_in_start.x(), tcr.run_in_start.y()));
                tower_pts.emplace_back(scale_(p.x()), scale_(p.y()));
            }
    }
    if (tower_pts.empty())
        return CompactedTowerZone();
    // Travels were dropped above; the side scrape is the one that matters (Bambu Studio 2.9.1 Print.cpp:4100): it
    // descends beside the wall at tower height, so the nozzle really occupies that ring.
    Polygon      tower_hull         = Geometry::convex_hull(tower_pts);
    const double side_scrape_margin = prime_tower_side_scrape_margin(config);
    if (side_scrape_margin > 0.) {
        const Polygons grown = offset(tower_hull, float(scaled(side_scrape_margin)));
        if (! grown.empty())
            tower_hull = grown.front();
    }
    return compacted_wipe_tower_zone(config, tower_hull);
}

bool final_purge_drop_clearance_ok(const Print &print, double purge_z)
{
    if (print.objects().empty())
        return true;

    const CompactedTowerZone zone = compacted_tower_zone_from_tool_changes(print);
    if (zone.empty())
        return true;

    for (const PrintObject *object : print.objects()) {
        // Edge, with Orca #17445: the printed top, so a raft counts here as in the checks below.
        const double object_top = unscaled<double>(object->print_z_max());
        // purge_z is machine-space (includes z_offset); object_top is object-space.
        const double rise       = object_top - (purge_z - print.config().z_offset.value);
        for (const PrintInstance &instance : object->instances()) {
            const Polygon inst_hull = compacted_tower_print_instance_hull(*object, instance);
            if (inst_hull.points.empty())
                continue;
            const CompactedTowerClearance clearance = compacted_wipe_tower_clearance(print.config(), zone, inst_hull, rise);
            if (rise > clearance.allowed_rise + EPSILON)
                return false;
        }
    }
    return true;
}

void Print::select_final_purge_variant(WipeTowerData &data)
{
    if (!data.final_purge_on_tower && !data.final_purge_no_drop) {
        data.final_purge_drop = false;
        return;
    }

    // purge_z is machine-space so it stays consistent with finalize() and with
    // final_purge_drop_clearance_ok (object_top is object-space). Recomputed from
    // current z_offset / no-sparse schedule: those can change without remaking the
    // tower (clearance keys are steps_gcode; instance / wipe_tower_x/y skip psWipeTower).
    const double   z_offset     = m_config.z_offset.value;
    const coordf_t layer_height = data.final_purge_layer_height;
    double         purge_z      = data.final_purge_last_z + layer_height + z_offset;
    if (wipe_tower_sparse_layers_skipped(m_config))
        purge_z = double(last_emitted_wipe_tower_z_nonbbl(data.tool_changes, float(z_offset))) + layer_height;

    const bool drop_ok = data.final_purge_will_ram && final_purge_drop_clearance_ok(*this, purge_z);
    data.final_purge_drop = drop_ok;

    const std::unique_ptr<WipeTower::ToolChangeResult> &src =
        (drop_ok && data.final_purge_on_tower) ? data.final_purge_on_tower : data.final_purge_no_drop;
    if (src)
        data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(*src);
    else
        data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(WipeTower::ToolChangeResult{});
}

Polygon compacted_wipe_tower_offender_outline(const Polygon &inst_hull, double body_clearance)
{
    // Exactly the half-clearance the check grew this instance by, so the halo drawn around an object is
    // the very outline that was tested against the tower ring of the same tier. Passing the clearance
    // the object was actually judged on keeps a short object from being drawn with the wide ring it is
    // not subject to.
    const Polygons grown = offset(inst_hull, float(scale_(compacted_tower_half_clearance(body_clearance))), jtRound, scale_(0.1));
    return grown.empty() ? inst_hull : grown.front();
}

// Shared user-facing message for every compacted-tower clearance failure. Height-limit and too-close
// are the same class of layout violation under "No sparse layers", so they share one wording.
static std::string compacted_wipe_tower_clearance_error()
{
    return L("The relative position of the model and the prime tower does not meet the requirements of the \"No sparse layers\" feature. Please adjust their relative positions, lower the model height, or turn off \"No sparse layers\".");
}

// Convex hull of one print instance in bed coordinates, the same outline both compacted tower checks
// compare against the tower.
static Polygon compacted_tower_print_instance_hull(const PrintObject &object, const PrintInstance &instance)
{
    Points pts;
    for (const ModelVolume *v : object.model_object()->volumes) {
        if (! v->is_model_part())
            continue;
        Polygon hull = v->get_convex_hull_2d(Geometry::assemble_transform(Vec3d::Zero(), instance.model_instance->get_rotation(),
                                                                          instance.model_instance->get_scaling_factor(), instance.model_instance->get_mirror()));
        hull.translate(instance.shift - object.center_offset());
        append(pts, hull.points);
    }
    return pts.empty() ? Polygon() : Geometry::convex_hull(pts);
}

// Footprint the compacted prime tower is expected to occupy on the plate, in bed coordinates.
// Before psWipeTower has run there is no tower geometry at all, so this falls back to the same
// estimate the plater builds its preview box from. Answering while the user is still arranging the
// plate is the whole point of the pre-slice check, and an estimate is all that can be had then.
static Polygon estimated_compacted_wipe_tower_footprint(const Print &print)
{
    const PrintConfig &config        = print.config();
    const size_t       filaments_cnt = print.extruders().size();
    if (filaments_cnt == 0)
        return Polygon();

    const WipeTowerData &wtd = print.wipe_tower_data(filaments_cnt);

    // Once the tower has been generated the mesh bottom already carries the brim, in tower-local
    // scaled coordinates. Pad by the extrusion half-width only and map it to the bed.
    if (wtd.wipe_tower_mesh_data.has_value() && ! wtd.wipe_tower_mesh_data->bottom.points.empty()) {
        Polygon footprint = wtd.wipe_tower_mesh_data->bottom;
        const double padding = compacted_tower_footprint_padding(config, 0.);
        if (padding > EPSILON) {
            const Polygons grown = offset(footprint, float(scale_(padding)), jtRound, scale_(0.1));
            if (! grown.empty())
                footprint = Geometry::convex_hull(grown);
        }
        footprint.rotate(Geometry::deg2rad(config.wipe_tower_rotation_angle.value));
        footprint.translate(Point(scale_(config.wipe_tower_x.get_at(print.get_plate_index()) + print.get_plate_origin()(0)),
                                  scale_(config.wipe_tower_y.get_at(print.get_plate_index()) + print.get_plate_origin()(1))));
        return footprint;
    }

    double depth = wtd.depth;
    if (depth < EPSILON)
        return Polygon();
    // wipe_tower_data() already squares a rib tower into width; fall back to the configured width
    // (or depth for a rib wall) when the estimate has not run yet.
    double width = wtd.width > EPSILON ? double(wtd.width)
                                       : (config.wipe_tower_wall_type.value == WipeTowerWallType::wtwRib ? depth :
                                                                                                           double(config.prime_tower_width.value));
    const double brim    = double(wtd.brim_width);
    const double padding = compacted_tower_footprint_padding(config, brim);
    Vec2d        local_min(-padding, -padding);
    width += 2. * padding;
    depth += 2. * padding;

    const Eigen::Rotation2Dd rot(Geometry::deg2rad(config.wipe_tower_rotation_angle.value));
    const Vec2d              translate(config.wipe_tower_x.get_at(print.get_plate_index()) + print.get_plate_origin()(0),
                                       config.wipe_tower_y.get_at(print.get_plate_index()) + print.get_plate_origin()(1));

    Polygon footprint;
    for (const Vec2d &corner : { local_min,
                                 Vec2d(local_min.x() + width, local_min.y()),
                                 Vec2d(local_min.x() + width, local_min.y() + depth),
                                 Vec2d(local_min.x(),         local_min.y() + depth) }) {
        const Vec2d p = rot * corner + translate;
        footprint.points.emplace_back(scale_(p.x()), scale_(p.y()));
    }
    return footprint;
}

// Pre-slice counterpart of validate_compacted_wipe_tower_clearance(). It applies the very same
// clearance rule, but to an estimated tower footprint instead of the real tool-change extrusions,
// which is what lets it run from Print::validate() before anything has been sliced. Reporting through
// polygons / height_polygons rather than by throwing is what puts the collision area and the height
// limit plane on the plater, exactly the way sequential printing does it.
StringObjectException Print::compacted_wipe_tower_clearance_valid(const Print &print, Polygons *polygons, std::vector<std::pair<Polygon, float>> *height_polygons)
{
    const PrintConfig &config = print.config();
    // Printed by object too: the one copy of such a plate prints beside the same tower, layer by layer.
    if (! wipe_tower_sparse_layers_skipped(config) || ! print.has_wipe_tower())
        return {};

    const CompactedTowerZone zone = compacted_wipe_tower_zone(config, estimated_compacted_wipe_tower_footprint(print));
    if (zone.empty())
        return {};

    StringObjectException exception;
    Polygons              offenders;
    bool                  body_tier_used = false;
    for (const PrintObject *object : print.objects()) {
        const double object_top = unscaled<double>(object->print_z_max());
        for (const PrintInstance &instance : object->instances()) {
            const Polygon inst_hull = compacted_tower_print_instance_hull(*object, instance);
            if (inst_hull.points.empty())
                continue;
            const CompactedTowerClearance clearance = compacted_wipe_tower_clearance(config, zone, inst_hull, object_top);
            // Orca: away from the toolhead only the rod and the lid limit an object, and whether it reaches
            // them depends on how far the compacted tower has grown by each tool change, which only slicing
            // tells. Measured from the plate, any object taller than the lid clearance was refused wherever
            // it stood. validate_compacted_wipe_tower_clearance() judges those against the real tower.
            if (! clearance.near_nozzle && ! clearance.near_body)
                continue;
            body_tier_used                          = body_tier_used || compacted_tower_body_tier(clearance);
            // Every tier the precise check applies is applied here too, otherwise an object standing
            // within the toolhead radius would pass here and then be rejected mid-slice, which is the
            // one outcome this check exists to prevent. The compacted tower base is unknown before
            // slicing, so the rise is measured from the plate rather than from the tower top; that
            // overstates it by the tower's own height and makes this check err strict, never lax.
            if (object_top <= clearance.allowed_rise + EPSILON)
                continue;

            // Height-limit and too-close cases share one user-facing message: both mean the layout
            // violates the "No sparse layers" clearance rule, and the remedies are the same.
            const std::string msg = compacted_wipe_tower_clearance_error();
            if (exception.string.empty()) {
                exception.string = msg;
                exception.object = instance.model_instance;
            } else {
                // Same wording for every offender; keep a single copy and drop the object pointer.
                exception.object = nullptr;
            }
            const Polygon outline = compacted_wipe_tower_offender_outline(inst_hull, clearance.body_clearance);
            offenders.emplace_back(outline);
            if (height_polygons)
                height_polygons->emplace_back(outline, float(clearance.allowed_rise));
        }
    }

    // Draw the tower's keep-out ring alongside the offending objects, so the collision area reads as
    // "this object reaches into the space the toolhead needs around the tower" rather than as a lone
    // highlighted object. Emitted only on a real collision; the plater discards polygons otherwise.
    // Only the rings some object on this plate is actually measured against are drawn, so that a ring
    // and an object outline touching always means that object is over its limit.
    if (polygons && ! offenders.empty()) {
        append(*polygons, compacted_wipe_tower_rings(zone, body_tier_used));
        append(*polygons, offenders);
    }
    return exception;
}

// With wipe_tower_no_sparse_layers the tower only grows on layers that carry a real toolchange,
// so it ends up far below the object and the nozzle has to descend to it. While the nozzle sits
// down on the compacted tower the rod is at tower_z + extruder_clearance_height_to_rod, and it
// sweeps the tower's Y band across the whole X axis. Anything already printed above that line and
// sharing the band gets hit. Nearer than the toolhead radius the head body hits the object well before
// the rod does, which is the horizontal half of the same problem. The spiral Z-hop that opens a wipe-
// tower travel also leaves the extrusion outline at a low Z, so the footprint used here is the
// deposited hull grown by the spiral circle's maximum reach. This mirrors both clearance checks of
// sequential printing, except that the tower is revisited over and over, so every object is compared
// against it.
void Print::validate_compacted_wipe_tower_clearance() const
{
    // Nothing to check when the tower is not compacted: it then follows the object as usual and the
    // regular by-layer clearance check already covers it. Asking wipe_tower_sparse_layers_skipped()
    // rather than the raw option keeps this from rejecting plates whose tower is in fact full height.
    // The towers of "Prime tower per object" are never compacted.
    if (! wipe_tower_sparse_layers_skipped(m_config))
        return;

    const std::vector<std::vector<WipeTower::ToolChangeResult>> &tool_changes = m_wipe_tower_data.tool_changes;
    if (tool_changes.empty() || m_objects.empty())
        return;

    // Compacted Z schedule used by the BBL (Type1) emitter. The non-BBL emitter always prints
    // layer 0 even when it is sparse, so its last printed Z can sit one first-layer height above
    // this schedule when the first layer only uses the highest-numbered filament.
    const std::vector<float> tower_z = compute_compacted_wipe_tower_z(tool_changes, float(m_config.z_offset.value));

    const CompactedTowerZone zone = compacted_tower_zone_from_tool_changes(*this);
    if (zone.empty())
        return;

    for (const PrintObject *object : m_objects) {
        const double object_top = unscaled<double>(object->print_z_max());
        for (const PrintInstance &instance : object->instances()) {
            const Polygon inst_hull = compacted_tower_print_instance_hull(*object, instance);
            if (inst_hull.points.empty())
                continue;

            // Report the worst layer rather than the first offending one, it is the one that explains the
            // collision best. The rise has to be known before the clearance: it is what selects the
            // horizontal tier, the nozzle cone being out of the head body's reach.
            double max_rise = 0.;
            for (size_t i = 0; i < tool_changes.size(); ++i) {
                if (tool_changes[i].empty() || wipe_tower_layer_is_sparse(tool_changes[i]))
                    continue;
                // Nothing above the current layer exists yet, so a tall object only counts up to it.
                const double rise = std::min(object_top, double(tool_changes[i].front().print_z)) - tower_z[i];
                if (rise > max_rise)
                    max_rise = rise;
            }

            const CompactedTowerClearance clearance = compacted_wipe_tower_clearance(m_config, zone, inst_hull, max_rise);
            if (max_rise <= clearance.allowed_rise + EPSILON)
                continue;
            // Same wording as compacted_wipe_tower_clearance_valid(): height-limit and too-close
            // share one message, since both are layout violations of "No sparse layers".
            throw Slic3r::SlicingError(compacted_wipe_tower_clearance_error());
        }
    }
}

// Outline of a prime tower of this size on its first layer, in bed coordinates (the plate origin is added, like for the
// objects). Empty for a size of 0.
static Polygons prime_tower_outline(const Print &print, double width, double depth, double height, double brim_width)
{
    const PrintConfig  &config          = print.config();
    const int           plate_index     = print.get_plate_index();
    const Vec3d         plate_origin    = print.get_plate_origin();
    const float         x               = config.wipe_tower_x.get_at(plate_index) + plate_origin(0);
    const float         y               = config.wipe_tower_y.get_at(plate_index) + plate_origin(1);
    const float         a               = config.wipe_tower_rotation_angle.value;

    Polygons outline;
    // No gate on "is there a tower": one that is not printed estimates to zero, so the hull
    // is degenerate and every check passes. Re-deriving it here missed towers printed with
    // no tool change to purge for (smooth timelapse / wrapping detection).
    if (width > EPSILON && depth > EPSILON) {
        Polygon wipe_tower_convex_hull = estimate_wipe_tower_first_layer_outline(config, resolve_wipe_tower_type(config), width, depth, height);
        if (brim_width > EPSILON) {
            Polygons brimmed = offset(wipe_tower_convex_hull, float(scale_(brim_width)));
            if (!brimmed.empty())
                wipe_tower_convex_hull = brimmed.front();
        }
        wipe_tower_convex_hull.rotate(Geometry::deg2rad(a));
        wipe_tower_convex_hull.translate(Point(scale_(x), scale_(y)));
        outline.push_back(wipe_tower_convex_hull);
    }
    return outline;
}

// Estimated outline of the prime tower's first layer, brim included, in bed coordinates (the plate origin
// is added, like for the objects). Empty when the plate prints no tower. Before the tower is generated this
// is the same estimate the plater draws, so a check built on it can run while the plate is still being laid
// out. with_brim = false leaves the brim (and the interface run-in reserve folded into it) out.
static Polygons estimated_prime_tower_outline(const Print &print, bool with_brim = true)
{
    // Custom G-code tool changes (MultiAsSingle) build a real tower on a plate whose objects
    // all use one filament, so they have to be counted or the hull collapses to a point.
    // The estimate resolves the effective width (a rib wall squares the tower).
    const WipeTowerData &estimate = print.wipe_tower_data(print.extruders(true).size());
    return prime_tower_outline(print, estimate.width, estimate.depth, estimate.height, with_brim ? estimate.brim_width : 0.);
}

// Review #1062 (a): with Bambu Studio's tower interface features a contact-layer purge or fill starts up to
// filament_tower_interface_pre_extrusion_dist beside the tower's left or right wall (WipeTower::contact_run_in_start).
// Bambu Studio reserves no room for it and neither does this tree; Print::validate() only warns. Contact layers exist
// only where at least two purge blocks (adhesiveness categories) are used, which is all that is known before slicing,
// so the warning is conservative. Returns the longest such distance, 0 when no run-in can happen.
static double bbs_contact_run_in_reach(const Print &print)
{
    const PrintConfig &config = print.config();
    if (!config.enable_prime_tower.value || !config.enable_tower_interface_features.value || print.wipe_tower_type() != WipeTowerType::Type1 ||
        !TowerInterface::bambu_features_supported(config))
        return 0.;
    std::set<int> categories;
    double        reach = 0.;
    for (unsigned int f : print.extruders(true)) {
        const int  configured = config.filament_adhesiveness_category.values.empty() ? 0 : config.filament_adhesiveness_category.get_at(f);
        const bool support    = config.filament_is_support.values.empty() ? false : bool(config.filament_is_support.get_at(f));
        const std::string type = config.filament_type.values.empty() ? std::string() : config.filament_type.get_at(f);
        categories.insert(WipeTower::adhesiveness_category(configured, type, support));
        if (!config.filament_tower_interface_pre_extrusion_dist.values.empty())
            reach = std::max(reach, double(config.filament_tower_interface_pre_extrusion_dist.get_at(f)));
    }
    return categories.size() > 1 ? reach : 0.;
}

// The strip of the bed the contact run-in may print in: the tower body widened by `reach` on its left and right.
static Polygons bbs_contact_run_in_strip(const Print &print, double reach)
{
    if (reach <= EPSILON)
        return {};
    const Polygons body = estimated_prime_tower_outline(print, false);
    if (body.empty())
        return {};
    BoundingBox box = get_extents(body);
    box.min.x() -= coord_t(scale_(reach));
    box.max.x() += coord_t(scale_(reach));
    return { box.polygon() };
}

static std::string bbs_contact_run_in_warning(double reach)
{
    return L("Prime Tower") +
           (boost::format(L(": on layers where a material starts or stops on the tower, its purge starts up to %1% mm to the left or "
                            "right of the tower (tower interface features), and a part is that close, so it may be touched there. "
                            "Move the part further from the tower or turn off \"Enable tower interface features\".")) %
            float_to_string_decimal_point(reach, 1))
               .str() +
           "\n";
}

// Review #1056 S1: how far the side scrape reaches beyond the tower brim - the part of its ring the brim
// does not already reserve. 0 with the scrape off or with a brim at least as wide as the scrape's reach.
static double side_scrape_ring_beyond_brim(const Print &print)
{
    const double margin = prime_tower_side_scrape_margin(print.config());
    if (margin <= 0.)
        return 0.;
    const double brim = print.wipe_tower_data(int(print.extruders(true).size())).brim_width;
    return std::max(0., margin - std::max(0., brim));
}

static Polygons grown_by(Polygons polygons, double distance)
{
    if (distance > 0. && ! polygons.empty())
        polygons = offset(polygons, float(scaled(distance)));
    return polygons;
}

static bool objects_layering_differs(const Print &print);

// Mixed layer heights with a prime tower: why the tower came out deeper than on a plate of one layer height.
static std::string mixed_layering_tower_depth_hint(const Print &print)
{
    if (! objects_layering_differs(print))
        return {};
    return std::string(L("The prime tower is deeper when the objects have different layer heights. Move it further from "
                         "the edge of the bed, or give all objects the same layer height.")) + "\n";
}

// Orca #15146: a tower placed where the bed has no corner (delta, circular or custom beds) is reported
// before slicing instead of only once the tower is generated (the exact check in _make_wipe_tower()).
// Only the body is tested here: the brim estimate can overshoot the generated brim and must not
// hard-fail a print that physically fits. Edge: tested against the whole bed, not the part every
// nozzle reaches (dual-nozzle reach keeps its own warning and prime_tower_reach_error()), and run
// last in Print::validate() so every other configuration error is still reported first.
std::string Print::prime_tower_off_bed_error() const
{
    const Print &print = *this;
    if (!print.has_wipe_tower())
        return {};
    // The scrape travels beside the wall, so where it reaches past the brim the bed has to hold it too.
    const Polygons body = grown_by(estimated_prime_tower_outline(print, /*with_brim=*/false), side_scrape_ring_beyond_brim(print));
    if (body.empty())
        return {};
    Polygon bed;
    bed.points = get_bed_shape(print.config());
    if (bed.size() < 3)
        return {};
    const Vec3d plate_origin = print.get_plate_origin();
    bed.translate(Point(scale_(plate_origin.x()), scale_(plate_origin.y())));
    if (diff(body, Polygons{bed}).empty())
        return {};
    return L("Prime Tower") + L(" is partially outside the printable area, and it cannot be printed.\n") + mixed_layering_tower_depth_hint(print);
}

// Dual-nozzle (H2D / H2C / X2D): every nozzle that prints on the prime tower must reach it. Which nozzles
// those are depends on how the filaments are grouped. Before slicing that is only known when the user fixed
// it (a manual map): the tower is then printed by exactly the nozzles the used filaments are mapped to, and
// one that cannot reach the tower makes the G-code unprintable. With automatic grouping the nozzle is not
// known yet, so before slicing only a warning is possible (see layered_print_cleareance_valid()); once the
// grouping has run (`grouping_done`, from Print::process()) the map in the config is the final one and is
// checked whatever the mode was. A printer whose filaments keep their own tool (Sovol M1D) is always known. Returns an
// empty string for everything that cannot be affected: one nozzle, no declared areas (the U1, the Creator 5), no tower,
// or nozzles that reach the same bed.
static std::string prime_tower_reach_error(const Print &print, bool grouping_done = false)
{
    const ExtruderAreas areas = print.get_extruder_areas();
    if (!areas.multi() || !areas.has_exclusive_regions())
        return {};
    const PrintConfig &config = print.config();
    const FilamentMapMode mode = config.filament_map_mode.value;
    const bool            fixed_tools = print.has_fixed_tools();
    if ((!grouping_done && !fixed_tools && mode != fmmManual && mode != fmmNozzleManual && !print.filament_map_decided()) || !print.has_wipe_tower())
        return {};
    // Print by object with several objects builds no tower.
    if (config.print_sequence == PrintSequence::ByObject && print.objects().size() > 1)
        return {};

    const Polygons tower = grown_by(estimated_prime_tower_outline(print), side_scrape_ring_beyond_brim(print));
    if (tower.empty())
        return {};
    // Moving the tower does not help when no area is reached by every nozzle (Orca #17439).
    if (areas.shared.empty())
        return L("The extruder printable areas share no common area, so the prime tower cannot be printed.");

    // Filaments (0-based) per nozzle (0-based) that print on the tower.
    std::vector<std::vector<unsigned int>> filaments_of(areas.count());
    const std::vector<int> &filament_map = grouping_done ? config.filament_map.values : print.filament_map_input();
    for (unsigned int f : print.extruders(true)) {
        if (!fixed_tools && f >= filament_map.size())
            continue;
        const int e = fixed_tools ? print.fixed_tool_of_filament(f) : filament_map[f] - 1;
        if (e >= 0 && e < int(areas.count()))
            filaments_of[size_t(e)].push_back(f);
    }
    // One line for all the tools of one head, which reach the same.
    if (fixed_tools)
        for (size_t e = 1; e < areas.count(); ++e)
            for (size_t first = 0; first < e; ++first)
                if (!filaments_of[first].empty() && diff(areas.printable[first], areas.printable[e]).empty() &&
                    diff(areas.printable[e], areas.printable[first]).empty()) {
                    append(filaments_of[first], std::move(filaments_of[e]));
                    filaments_of[e].clear();
                    std::sort(filaments_of[first].begin(), filaments_of[first].end());
                    break;
                }

    const Vec3d        origin = print.get_plate_origin();
    const ExtruderAreas world = translate_extruder_areas(areas, Vec2d(origin(0), origin(1)));
    // The tower outline is an estimate (no real layout yet), so allow a little slack at the edge of a nozzle's reach.
    constexpr double slack_mm = 0.5;
    std::string text;
    for (size_t e = 0; e < areas.count(); ++e) {
        if (filaments_of[e].empty())
            continue;
        if (footprint_within(tower, world.printable[e], slack_mm))
            continue;
        std::string filament_list;
        for (size_t i = 0; i < filaments_of[e].size(); ++i)
            filament_list += (i == 0 ? "" : ", ") + std::to_string(filaments_of[e][i] + 1);
        const BoundingBox bb = get_extents(areas.printable[e]);
        if (fixed_tools) {
            if (!text.empty())
                text += "\n";
            text += Slic3r::format(_u8L("The prime tower is outside what the tool of filament %1% can reach (X:%2$.0f-%3$.0f, Y:%4$.0f-%5$.0f). "
                                        "Move the prime tower toward the middle of the plate."),
                                   filament_list, unscale<double>(bb.min.x()), unscale<double>(bb.max.x()), unscale<double>(bb.min.y()),
                                   unscale<double>(bb.max.y()));
            continue;
        }
        const std::string nozzle = areas.count() == 2 ? (e == 0 ? _u8L("left") : _u8L("right"))
                                                      : Slic3r::format(_u8L("nozzle %1%"), e + 1);
        if (!text.empty())
            text += "\n";
        text += Slic3r::format(_u8L("The prime tower is outside what the %1% nozzle can reach (X:%2$.0f-%3$.0f, Y:%4$.0f-%5$.0f), "
                                    "and filament %6% (assigned to that nozzle) prints on the tower. "
                                    "Move the prime tower toward the middle of the plate, or change the filament grouping."),
                               nozzle, unscale<double>(bb.min.x()), unscale<double>(bb.max.x()), unscale<double>(bb.min.y()),
                               unscale<double>(bb.max.y()), filament_list);
    }
    return text;
}


//BBS
static StringObjectException layered_print_cleareance_valid(const Print &print, StringObjectException *warning)
{
    std::vector<const PrintInstance*> print_instances_ordered = sort_object_instances_by_model_order(print, true);
    if (print_instances_ordered.size() < 1)
        return {};

    const auto& print_config = print.config();
    Polygons exclude_polys = get_bed_excluded_area(print_config);
    const Vec3d print_origin = print.get_plate_origin();
    std::for_each(exclude_polys.begin(), exclude_polys.end(),
                  [&print_origin](Polygon& p) { p.translate(scale_(print_origin.x()), scale_(print_origin.y())); });

    std::map<const PrintInstance*, Polygon> map_model_object_to_convex_hull;
    // sequential_print_horizontal_clearance_valid
    Polygons convex_hulls_other;
    for (int k = 0; k < print_instances_ordered.size(); k++)
    {
        auto& inst = print_instances_ordered[k];
        auto it_convex_hull = map_model_object_to_convex_hull.find(inst);
        // Get convex hull of all printable volumes assigned to this print object.
        const ModelInstance* model_instance0 = inst->model_instance;
        if (it_convex_hull == map_model_object_to_convex_hull.end()) {
            // Calculate the convex hull of a printable object.
            auto convex_hull0 = inst->print_object->model_object()->convex_hull_2d(
                Geometry::assemble_transform(Vec3d::Zero(), model_instance0->get_rotation(), model_instance0->get_scaling_factor(), model_instance0->get_mirror()));

            double z_diff = Geometry::rotation_diff_z(model_instance0->get_rotation(), inst->model_instance->get_rotation());
            if (std::abs(z_diff) > EPSILON)
                convex_hull0.rotate(z_diff);

            // instance.shift is a position of a centered object, while model object may not be centered.
            // Conver the shift from the PrintObject's coordinates into ModelObject's coordinates by removing the centering offset.
            convex_hull0.translate(inst->shift - inst->print_object->center_offset());

            it_convex_hull = map_model_object_to_convex_hull.emplace_hint(it_convex_hull, inst, convex_hull0);
        }
        Polygon& convex_hull = it_convex_hull->second;
        Polygons convex_hulls_temp;
        convex_hulls_temp.push_back(convex_hull);
        if (!intersection(convex_hulls_other, convex_hulls_temp).empty()) {
            if (warning) {
                // ORCA #12122: one entry for the whole plate - every too-close instance is listed, the first one is the jump target.
                const std::string msg = inst->model_instance->get_object()->name + L(" is too close to others, there may be collisions when printing.");
                if (warning->string.empty()) {
                    warning->string = msg;
                    warning->object = inst->model_instance;
                } else {
                    warning->string += "\n" + msg;
                    if (!warning->object)
                        warning->object = inst->model_instance;
                }
                warning->is_warning = true;
                warning->type       = STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT;
            }
        }
        if (!intersection(exclude_polys, convex_hull).empty()) {
            return {inst->model_instance->get_object()->name + L(" is too close to exclusion area, there may be collisions when printing.") + "\n", inst->model_instance};
            /*if (warning) {
                warning->string = inst->model_instance->get_object()->name + L(" is too close to exclusion area, there may be collisions when printing.") + "\n";
                warning->object = inst->model_instance->get_object();
            }*/
        }
        convex_hulls_other.emplace_back(convex_hull);
    }

    //BBS: add the wipe tower check logic
    const PrintConfig &       config   = print.config();
    const Vec3d         plate_origin = print.get_plate_origin();
    Polygons            convex_hulls_temp = estimated_prime_tower_outline(print);
    // Bambu Studio 2.9.1 (Print.cpp:1215-1221): the side scrape takes the nozzle outside the tower wall, so the object
    // and exclusion area checks reserve that ring too (grown in every direction, independent of the rotation).
    if (const double side_scrape_margin = prime_tower_side_scrape_margin(config); side_scrape_margin > 0. && !convex_hulls_temp.empty())
        convex_hulls_temp = offset(convex_hulls_temp, float(scaled(side_scrape_margin)));
    if (!intersection(convex_hulls_other, convex_hulls_temp).empty()) {
        if (warning) {
            if (!warning->string.empty() && warning->string.back() != '\n')
                warning->string += "\n";
            warning->string += L("Prime Tower") + L(" is too close to others, and collisions may be caused.\n");
        }
    }
    // Review #1062 (a): parts in the strip the contact-layer run-in prints in.
    if (warning) {
        const double   reach = bbs_contact_run_in_reach(print);
        const Polygons strip = bbs_contact_run_in_strip(print, reach);
        if (!strip.empty() && !intersection(convex_hulls_other, strip).empty()) {
            if (!warning->string.empty() && warning->string.back() != '\n')
                warning->string += "\n";
            warning->string += bbs_contact_run_in_warning(reach);
            warning->is_warning = true;
        }
    }
    // Dual-nozzle (H2D / H2C / X2D): every nozzle that changes filament purges into the tower, so it must sit
    // where each of them reaches. With automatic filament grouping the nozzles are not known before slicing,
    // so this is only a warning (the tower outline is an estimate too). A manual grouping names the nozzles,
    // and prime_tower_reach_error() makes it an error for the ones that cannot reach the tower.
    const FilamentMapMode map_mode = config.filament_map_mode.value;
    if (warning && !convex_hulls_temp.empty() && map_mode != fmmManual && map_mode != fmmNozzleManual && !print.filament_map_decided() &&
        !print.has_fixed_tools()) {
        const ExtruderAreas areas = print.get_extruder_areas();
        if (areas.multi() && areas.has_exclusive_regions()) {
            const ExtruderAreas world = translate_extruder_areas(areas, Vec2d(plate_origin(0), plate_origin(1)));
            if (world.shared.empty()) {
                if (!warning->string.empty() && warning->string.back() != '\n')
                    warning->string += "\n";
                warning->string += L("The extruder printable areas share no common area, so the prime tower cannot be printed.\n");
            } else if (!footprint_within(convex_hulls_temp, world.shared)) {
                if (!warning->string.empty() && warning->string.back() != '\n')
                    warning->string += "\n";
                warning->string += L("Prime Tower") + L(" is outside the area both nozzles can reach, so the nozzle that cannot reach it cannot purge into it. Move it into the middle of the plate.\n");
            }
        }
    }
    if (!intersection(exclude_polys, convex_hulls_temp).empty()) {
        /*if (warning) {
            warning->string += L("Prime Tower is too close to exclusion area, there may be collisions when printing.\n");
        }*/
        return {L("Prime Tower") + L(" is too close to exclusion area, and collisions will be caused.\n")};
    }
    return {};
}

// Printing by object, a combined skirt goes round the whole plate and is built with the first copies. The head then goes down
// to the bed inside it for the next one: only a skirt lower than the nozzle tip is long stays clear of the head. The layers the
// last copy prints are laid as by layer, so they don't count. Needs the print order of sequential_print_clearance_valid().
static StringObjectException by_object_combined_skirt_error(const Print &print)
{
    const PrintConfig &config = print.config();
    if (config.skirt_loops.value <= 0 || config.skirt_type.value != stCombined || !(print.has_skirt() || print.has_infinite_skirt()) ||
        print.printed_copies_count() < 2)
        return {};

    int last = 0;
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &instance : object->instances())
            last = std::max(last, instance.model_instance->arrange_order);

    double top = 0.;
    for (const PrintObject *object : print.objects()) {
        if (std::all_of(object->instances().begin(), object->instances().end(),
                        [last](const PrintInstance &instance) { return instance.model_instance->arrange_order == last; }))
            continue;
        double skirt_top = unscale<double>(object->print_z_max());
        if (!print.has_infinite_skirt()) {
            // Not sliced yet: the thickest layers the object can have, raft included.
            const SlicingParameters &params = object->slicing_parameters();
            double layer_height = object->model_object()->has_custom_layering() ? params.max_layer_height : params.layer_height;
            if (params.raft_layers() > 0)
                layer_height = std::max({ layer_height, params.base_raft_layer_height, params.interface_raft_layer_height, params.contact_raft_layer_height });
            skirt_top = std::min(skirt_top, params.first_print_layer_height + (config.skirt_height.value - 1) * layer_height);
        }
        top = std::max(top, skirt_top);
    }
    if (top < config.nozzle_height.value)
        return {};

    // TRN %1%: height of the skirt in mm, %2%: the "Nozzle height" setting in mm. "Skirt type", "Per object", "Draft shield" and
    // "By layer" are the names of settings and of their values.
    return { (boost::format(L("Printing by object, the head would hit the skirt or draft shield around the plate: it is %1% mm tall when the next "
                              "object starts, and only %2% mm fit under the head. Set Skirt type to Per object, lower the skirt or turn "
                              "off the draft shield, or print by layer.")) %
              Slic3r::float_to_string_decimal_point(top, 2) % Slic3r::float_to_string_decimal_point(config.nozzle_height.value, 2)).str(),
             nullptr, "skirt_type" };
}

// Review #1056 S1: print by object runs sequential_print_clearance_valid() instead of the by-layer check, which has
// no tower test, yet a single object printed "by object" still builds a tower when it changes filament. The same
// tower / object test as by layer (the brimmed outline grown by the side scrape's reach), and the same warning.
static StringObjectException by_object_tower_clearance_warning(const Print &print)
{
    if (! print.has_wipe_tower() || print.objects().size() != 1)
        return {};
    Polygons tower = estimated_prime_tower_outline(print);
    if (tower.empty())
        return {};
    if (const double margin = prime_tower_side_scrape_margin(print.config()); margin > 0.)
        tower = offset(tower, float(scaled(margin)));
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &inst : object->instances()) {
            const ModelInstance *model_instance = inst.model_instance;
            Polygon hull = object->model_object()->convex_hull_2d(
                Geometry::assemble_transform(Vec3d::Zero(), model_instance->get_rotation(), model_instance->get_scaling_factor(), model_instance->get_mirror()));
            hull.translate(inst.shift - object->center_offset());
            if (! intersection(Polygons{ hull }, tower).empty()) {
                StringObjectException w;
                w.string     = L("Prime Tower") + L(" is too close to others, and collisions may be caused.\n");
                w.is_warning = true;
                return w;
            }
            // Review #1062 (a): the strip the contact-layer run-in prints in.
            const double   reach = bbs_contact_run_in_reach(print);
            const Polygons strip = bbs_contact_run_in_strip(print, reach);
            if (! strip.empty() && ! intersection(Polygons{ hull }, strip).empty()) {
                StringObjectException w;
                w.string     = bbs_contact_run_in_warning(reach);
                w.is_warning = true;
                return w;
            }
        }
    return {};
}

bool Print::check_multi_filaments_compatibility(const std::vector<std::string>& filament_types)
{
    bool has_high_temperature_filament = false;
    bool has_low_temperature_filament = false;

    for (const auto& type : filament_types) {
        if (get_filament_temp_type(type) ==FilamentTempType::HighTemp)
            has_high_temperature_filament = true;
        else if (get_filament_temp_type(type) == FilamentTempType::LowTemp)
            has_low_temperature_filament = true;
    }

    if (has_high_temperature_filament && has_low_temperature_filament)
        return false;

    return true;
}

bool Print::is_filaments_compatible(const std::vector<int>& filament_types)
{
    bool has_high_temperature_filament = false;
    bool has_low_temperature_filament = false;

    for (const auto& type : filament_types) {
        if (type == FilamentTempType::HighTemp)
            has_high_temperature_filament = true;
        else if (type == FilamentTempType::LowTemp)
            has_low_temperature_filament = true;
    }

    if (has_high_temperature_filament && has_low_temperature_filament)
        return false;

    return true;
}
int Print::get_compatible_filament_type(const std::set<int>& filament_types)
{
    bool has_high_temperature_filament = false;
    bool has_low_temperature_filament = false;

    for (const auto& type : filament_types) {
        if (type == FilamentTempType::HighTemp)
            has_high_temperature_filament = true;
        else if (type == FilamentTempType::LowTemp)
            has_low_temperature_filament = true;
    }

    if (has_high_temperature_filament && has_low_temperature_filament)
        return HighLowCompatible;
    else if (has_high_temperature_filament)
        return HighTemp;
    else if (has_low_temperature_filament)
        return LowTemp;
    return HighLowCompatible;
}

//BBS: this function is used to check whether multi filament can be printed
StringObjectException Print::check_multi_filament_valid(const Print& print)
{
    auto print_config = print.config();
    std::vector<unsigned int> extruders = print.extruders();
    std::vector<std::string> filament_types;
    filament_types.reserve(extruders.size());

    for (const auto& extruder_idx : extruders)
        filament_types.push_back(print_config.filament_type.get_at(extruder_idx));

    if (!check_multi_filaments_compatibility(filament_types))
        return {L("Cannot print multiple filaments which have large difference of temperature together. Otherwise, the extruder and nozzle may be blocked or damaged during printing.")};

    return {std::string()};
}

// Precondition: Print::validate() requires the Print::apply() to be called its invocation.
//BBS: refine seq-print validation logic
// Dual-nozzle (H2D / H2C / X2D): each nozzle reaches only part of the bed (extruder_printable_area) and only up
// to its own height (extruder_printable_height). A filament tied to one nozzle must only print what that nozzle
// reaches; Bambu Studio refuses such a plate, so does this. Returns an empty string for everything that cannot
// be affected: one nozzle, no declared areas (the U1), or nozzles that reach the same bed to the same height.
// What each nozzle reaches of every copy of every object. Empty when nothing is out of reach of any.
static std::vector<ObjectReach> object_reaches(const Print &print, const ExtruderAreas &areas, std::vector<const ModelObject*> &owners)
{
    std::vector<ObjectReach> reaches;
    if (!areas.multi() || (!areas.has_exclusive_regions() && !areas.has_height_limits()))
        return reaches;

    // Print instances sit in the plate grid; the areas are plate-local like printable_area.
    const Vec3d origin = print.get_plate_origin();
    const Point shift(scaled(origin.x()), scaled(origin.y()));

    for (const PrintObject *object : print.objects()) {
        const ModelObject *model_object = object->model_object();
        std::vector<int>   filaments;
        for (unsigned int f : object->object_extruders())
            filaments.push_back(int(f));
        if (filaments.empty())
            continue;
        for (const PrintInstance &instance : object->instances()) {
            Polygon hull = model_object->convex_hull_2d(instance.model_instance->get_matrix());
            hull.translate(-shift);
            ObjectReach reach;
            reach.id        = int(owners.size());
            reach.filaments = filaments;
            reach.reach     = extruders_reaching(areas, Polygons{ std::move(hull) }, model_object->instance_bounding_box(*instance.model_instance, false).max.z());
            owners.push_back(model_object);
            reaches.push_back(std::move(reach));
        }
    }
    return reaches;
}

static std::string nozzle_side_name(size_t extruder) { return extruder == 0 ? _u8L("left") : _u8L("right"); }

std::vector<int> Print::rack_pin_map(const std::vector<int> &map) const
{
    if (m_filament_map_decided || !rack_pins_follow_grouping(m_config))
        return map;
    const std::vector<unsigned int> used = this->extruders();
    if (!has_used_rack_pins(m_config, used))
        return map;
    std::vector<std::set<int>> out_of_reach;
    // Several objects print the map as it is, and extruder_reach_error() judges them as wholes.
    if (m_objects.size() > 1) {
        const ExtruderAreas             areas = this->get_extruder_areas();
        std::vector<const ModelObject*> owners;
        out_of_reach.resize(areas.count());
        for (const ObjectReach &object : object_reaches(*this, areas, owners))
            for (size_t e = 0; e < std::min(object.reach.size(), out_of_reach.size()); ++e)
                if (!object.reach[e])
                    out_of_reach[e].insert(object.filaments.begin(), object.filaments.end());
    }
    return rack_pin_filament_map(m_config, used, map, out_of_reach);
}

std::string Print::rack_pin_conflict_error(const ModelObject **object) const
{
    if (m_config.print_sequence != PrintSequence::ByObject || m_objects.size() < 2 || !rack_pins_follow_grouping(m_config))
        return {};
    const std::vector<unsigned int> used = this->extruders();
    if (!has_used_rack_pins(m_config, used))
        return {};
    const std::vector<RackPinConflict> conflicts = rack_pin_conflicts(m_config, used, this->rack_pin_map(this->filament_map_input()));
    if (conflicts.empty())
        return {};
    std::vector<const ModelObject*> owners;
    const std::vector<ObjectReach>  reaches = object_reaches(*this, this->get_extruder_areas(), owners);
    std::string                     text;
    for (const RackPinConflict &conflict : conflicts) {
        const size_t       other = 1 - conflict.extruder;
        const ModelObject *held  = nullptr;
        for (const ObjectReach &reach : reaches)
            if (held == nullptr && other < reach.reach.size() && !reach.reach[other] &&
                std::find(reach.filaments.begin(), reach.filaments.end(), int(conflict.filament)) != reach.filaments.end())
                held = owners[size_t(reach.id)];
        if (object != nullptr && *object == nullptr)
            *object = held;
        if (!text.empty())
            text += "\n";
        text += Slic3r::format(_u8L("Filament %1% has to print with the %2% nozzle (%3% mm), because the %4% nozzle does not reach %5%. "
                                    "Filament %6% is pinned to a %7% mm rack nozzle, and the printer cannot change between two rack nozzle "
                                    "sizes during a print. Move it to where the %4% nozzle reaches, or remove the rack nozzle size of "
                                    "filament %6%."),
                               conflict.filament + 1, nozzle_side_name(conflict.extruder), format_diameter_to_str(conflict.size),
                               nozzle_side_name(other), held != nullptr ? held->name : _u8L("everything it prints, or the prime tower"),
                               conflict.pinned + 1, format_diameter_to_str(conflict.pinned_size));
    }
    return text;
}

// The same for a printer whose filaments keep their own tool (Sovol M1D: the left head reaches X 0-300, the right one
// 60-360). An object of several filaments may stand where each tool reaches its own part, so it is refused here only when it
// leaves what its tools reach together; which part each of them prints where is checked on the finished G-code
// (check_gcode_extruder_reach()).
static std::string fixed_tool_reach_error(const Print &print, const ModelObject **first_object)
{
    const ExtruderAreas areas = print.fixed_tool_areas();
    if (areas.printable.empty())
        return {};
    // Print instances sit in the plate grid; the areas are plate-local like printable_area.
    const Vec3d              origin = print.get_plate_origin();
    const Point              shift(scaled(origin.x()), scaled(origin.y()));
    std::vector<std::string> lines;
    for (const PrintObject *object : print.objects()) {
        const ModelObject *model_object = object->model_object();
        std::string        filaments;
        std::set<size_t>   tools;
        bool               known = true;
        for (unsigned int f : object->object_extruders()) {
            const int tool = print.fixed_tool_of_filament(f);
            known &= tool >= 0 && size_t(tool) < areas.count();
            tools.insert(size_t(std::max(0, tool)));
            filaments += (filaments.empty() ? "" : ", ") + std::to_string(f + 1);
        }
        if (!known || tools.empty())
            continue;
        Polygons reach;
        double   height = 0.; // 0 = no limit
        bool     limited = true;
        for (size_t tool : tools) {
            append(reach, areas.printable[tool]);
            limited &= areas.height_limit(tool) > 0.;
            height = std::max(height, areas.height_limit(tool));
        }
        reach = union_(reach);
        for (const PrintInstance &instance : object->instances()) {
            Polygon hull = model_object->convex_hull_2d(instance.model_instance->get_matrix());
            hull.translate(-shift);
            const double top = model_object->instance_bounding_box(*instance.model_instance, false).max.z();
            if (footprint_within(Polygons{ std::move(hull) }, reach) && (!limited || top <= height + REACH_TOLERANCE_Z))
                continue;
            if (*first_object == nullptr)
                *first_object = model_object;
            const BoundingBox bb   = get_extents(reach);
            std::string       line = Slic3r::format(_u8L("%1% is outside what the tool of filament %2% can reach (%3%)."), model_object->name, filaments,
                                                    Slic3r::format("X:%1$.0f-%2$.0f, Y:%3$.0f-%4$.0f, Z:0-%5$.0f", unscale<double>(bb.min.x()),
                                                                   unscale<double>(bb.max.x()), unscale<double>(bb.min.y()), unscale<double>(bb.max.y()),
                                                                   limited ? height : print.config().printable_height.value));
            if (std::find(lines.begin(), lines.end(), line) == lines.end())
                lines.push_back(std::move(line));
        }
    }
    if (lines.empty())
        return {};
    // Three are enough to see what is wrong.
    std::string text;
    for (size_t i = 0; i < lines.size() && i < 3; ++i)
        text += lines[i] + "\n";
    if (print.print_mode().copy_or_mirror())
        return text + _u8L("Move the object into that area.");
    return text + _u8L("Move the object into that area, or print it with a filament whose tool reaches it.");
}

static std::string extruder_reach_error(const Print &print, const ModelObject **first_object)
{
    if (print.has_fixed_tools())
        return fixed_tool_reach_error(print, first_object);
    const ExtruderAreas             areas = print.get_extruder_areas();
    std::vector<const ModelObject*> owners; // ObjectReach::id -> the model object
    const std::vector<ObjectReach>  reaches = object_reaches(print, areas, owners);
    if (reaches.empty())
        return {};

    // Print by object with several objects skips the filament grouping, so the filament_map the settings carry
    // is what the G-code uses even when the plate says "auto"; treat it as binding there too. Not a map decided before
    // slicing: it knows what each filament prints, where this only knows whole objects.
    const FilamentMapMode mode       = print.config().filament_map_mode.value;
    const bool            sequential = print.config().print_sequence == PrintSequence::ByObject && print.objects().size() > 1 &&
                                       !print.filament_map_decided();
    const bool            binding    = mode == fmmManual || mode == fmmNozzleManual || sequential;
    // R1 (rack pins): a by-object plate of an automatic map prints the map the pin rules move (as
    // Print::group_print_by_object writes it); check that one. The plate map itself everywhere else.
    const std::vector<int> map = print.config().print_sequence == PrintSequence::ByObject ? print.rack_pin_map(print.filament_map_input()) :
                                                                                            print.filament_map_input();
    const std::vector<ReachViolation> violations = find_reach_violations(reaches, areas.count(), map, binding);
    if (violations.empty())
        return {};

    auto nozzle_name = [&areas](int e) -> std::string {
        if (areas.count() == 2)
            return e == 0 ? _u8L("left") : _u8L("right");
        return Slic3r::format(_u8L("nozzle %1%"), e + 1);
    };
    auto object_names = [&owners](const std::vector<int> &ids) {
        std::string names;
        for (size_t i = 0; i < ids.size() && i < 3; ++i)
            names += (i == 0 ? "" : ", ") + owners[size_t(ids[i])]->name;
        if (ids.size() > 3)
            names += Slic3r::format(_u8L(" and %1% more"), ids.size() - 3);
        return names;
    };
    auto range_text = [&areas, &print](int e) {
        const BoundingBox bb = get_extents(areas.printable[size_t(e)]);
        const double      z  = areas.height_limit(size_t(e)) > 0. ? areas.height_limit(size_t(e)) : print.config().printable_height.value;
        return Slic3r::format("X:%1$.0f-%2$.0f, Y:%3$.0f-%4$.0f, Z:0-%5$.0f", unscale<double>(bb.min.x()), unscale<double>(bb.max.x()),
                              unscale<double>(bb.min.y()), unscale<double>(bb.max.y()), z);
    };

    std::string text;
    for (const ReachViolation &v : violations) {
        if (!text.empty())
            text += "\n";
        if (*first_object == nullptr && !v.object_ids.empty())
            *first_object = owners[size_t(v.object_ids.front())];
        if (v.extruder >= 0)
            text += Slic3r::format(tied_to_rack_nozzle(print.config(), unsigned(v.filament), size_t(v.extruder)) ?
                                       _u8L("Filament %1% is assigned to the %2% nozzle, but %3% is outside what that nozzle can reach (%4%). "
                                            "Move the object into the area the %2% nozzle reaches, or remove the filament's rack nozzle size.") :
                                       _u8L("Filament %1% is assigned to the %2% nozzle, but %3% is outside what that nozzle can reach (%4%). "
                                            "Move the object into the area the %2% nozzle reaches, or assign the filament to the other nozzle."),
                                   v.filament + 1, nozzle_name(v.extruder), object_names(v.object_ids), range_text(v.extruder));
        else
            text += Slic3r::format(_u8L("No nozzle can print everything filament %1% is used for: %2% are outside what some nozzle can reach. "
                                        "Move them so every object using this filament fits one nozzle's reach."),
                                   v.filament + 1, object_names(v.object_ids));
    }
    return text;
}

static std::vector<unsigned int> used_mixed_filament_ids(const Print &print);

// Mixed layer heights with a prime tower: each object's layer_height, and when an object has a variable layer height
// profile or height range modifiers every object's profile (as its slicing uses it), the inputs of mixed_layering_differs().
static void objects_layering(const Print &print, std::vector<double> &layer_heights, std::vector<std::vector<double>> &profiles)
{
    const auto objects = print.objects();
    layer_heights.clear();
    profiles.clear();
    for (const PrintObject *object : objects)
        layer_heights.emplace_back(object->slicing_parameters().layer_height);
    if (objects.size() < 2 ||
        std::none_of(objects.begin(), objects.end(), [](const PrintObject *object) { return object->model_object()->has_custom_layering(); }))
        return;
    profiles.resize(objects.size());
    for (size_t i = 0; i < objects.size(); ++i)
        PrintObject::update_layer_height_profile(*objects[i]->model_object(), objects[i]->slicing_parameters(), profiles[i], objects[i]);
}

// Mixed layer heights with a prime tower: whether the objects' layering differs in what the plate tower can follow
// (PR 1: layer_height; PR 3: variable layer height profiles and height range modifiers): mixed_layering_differs(), the
// comparisons validate_wipe_tower_layering() has always refused on, and the test the pre-slice estimate makes too. False
// on every plate whose objects share their layers, so those keep the old check line for line.
static bool objects_layering_differs(const Print &print)
{
    std::vector<double>              layer_heights;
    std::vector<std::vector<double>> profiles;
    objects_layering(print, layer_heights, profiles);
    return mixed_layering_differs(layer_heights, profiles);
}

// Whether the printer holds nozzles of more than one size: its extruders' sizes
// and every rack nozzle (the project's rack, the preset's, or the machine's default rack of the extruder's size).
static bool printer_has_mixed_nozzle_sizes(const PrintConfig &config)
{
    std::vector<double> sizes = config.nozzle_diameter.values; // Print::apply already put nozzle_diameter_override over it
    for (const std::vector<RackNozzle> &rack : extruder_rack_nozzles(config))
        for (const RackNozzle &nozzle : rack)
            sizes.emplace_back(nozzle.diameter);
    return has_mixed_nozzle_diameters(sizes);
}

// Mixed layer heights with a prime tower, v1 (design D4-D9, D13): the plates that keep refusing a tower over objects of
// different layer heights, each with its reason. Empty when such a plate may print one. Reads config and model state
// only, never sliced layers, so validate() before slicing and ToolOrdering after it get the same answer.
static StringObjectException mixed_layering_tower_exclusion(const Print &print)
{
    const PrintConfig &config  = print.config();
    const auto         objects = print.objects();
    const PrintObject *first   = objects.front();
    for (const PrintObject *object : objects)
        if (std::abs(object->slicing_parameters().first_print_layer_height - first->slicing_parameters().first_print_layer_height) > EPSILON)
            return {L("The prime tower can print objects with different layer heights only when they share the first layer "
                      "height. Set an initial layer height above 0, or give all objects the same layer height."),
                    object, "initial_layer_print_height"};
    for (const PrintObject *object : objects)
        if (object->slicing_parameters().raft_layers() > 0)
            return {L("The prime tower cannot yet print objects with different layer heights over a raft. Remove the raft, "
                      "or give all objects the same layer height."),
                    object, "raft_layers"};
    // PR 3: variable layer height profiles and height range modifiers are no longer refused; the tower threshold then
    // follows the objects' layers locally (wipe_tower_mixed_layering_local()).
    // Every nozzle the printer can print with, rack nozzles included (H3C: one nozzle_diameter entry and a rack of nine;
    // H2C: a rack on one extruder), and the sizes the plate's filaments land on: the slab tower and AdaptiveLayerMerge
    // take over on such plates (Print::uses_multiple_nozzle_diameters()).
    if (printer_has_mixed_nozzle_sizes(config) || print.uses_multiple_nozzle_diameters())
        return {L("The prime tower cannot print objects with different layer heights on a printer with nozzles of different "
                  "sizes. Give all objects the same layer height."),
                nullptr, "layer_height"};
    if (wipe_tower_sparse_layers_skipped(config))
        return {L("The prime tower cannot yet print objects with different layer heights with \"No sparse layers\" on. "
                  "Turn it off, or give all objects the same layer height."),
                nullptr, "wipe_tower_no_sparse_layers"};
    if (config.timelapse_type.value == TimelapseType::tlSmooth)
        return {L("The prime tower cannot yet print objects with different layer heights with a smooth timelapse. Use the "
                  "traditional timelapse, or give all objects the same layer height."),
                nullptr, "timelapse_type"};
    if (print.consistent_layer_time_tower())
        return {L("The prime tower cannot yet print objects with different layer heights with the consistent layer time "
                  "tower. Turn \"Use the prime tower\" off, or give all objects the same layer height."),
                nullptr, "consistent_layer_time_tower"};
    if (config.wipe_tower_sparse_layers_combination.value)
        return {L("The prime tower cannot yet print objects with different layer heights with \"Combine sparse layers\" on. "
                  "Turn it off, or give all objects the same layer height."),
                nullptr, "wipe_tower_sparse_layers_combination"};
    if (config.dithering_local_z_mode.value || ! used_mixed_filament_ids(print).empty())
        return {L("The prime tower cannot yet print objects with different layer heights when the plate uses a mixed "
                  "filament (Local-Z or mixed color sublayers). Give all objects the same layer height."),
                nullptr, "layer_height"};
    if (config.print_sequence == PrintSequence::ByObject)
        return {L("The prime tower cannot print objects with different layer heights by object. Turn on a prime tower per "
                  "object, print by layer, or give all objects the same layer height."),
                nullptr, "print_sequence"};
    return {};
}

bool Print::wipe_tower_mixed_layering() const
{
    // The plate tower only: a copy's own tower (per-object prime towers) never runs the plate-wide check.
    return this->has_wipe_tower() && objects_layering_differs(*this) && this->validate_wipe_tower_layering().string.empty();
}

bool Print::wipe_tower_mixed_layering_local() const
{
    return std::any_of(m_objects.begin(), m_objects.end(), [](const PrintObject *object) { return object->model_object()->has_custom_layering(); }) &&
           this->wipe_tower_mixed_layering();
}

bool Print::shared_pass_layering_without_tower() const
{
    // The cheap tests first: most plates stop here.
    if (this->has_wipe_tower() || m_objects.size() < 2 || m_config.print_sequence == PrintSequence::ByObject ||
        m_config.timelapse_type.value == TimelapseType::tlSmooth || this->extruders().size() < 2)
        return false;
    if (! objects_layering_differs(*this))
        return false;
    // The limits a tower plate has for the groups too (mixed_layering_tower_exclusion(), less the tower's own): the
    // first layer shared, no raft, one nozzle size, no Local-Z or mixed filament.
    const PrintObject *first = m_objects.front();
    for (const PrintObject *object : m_objects)
        if (std::abs(object->slicing_parameters().first_print_layer_height - first->slicing_parameters().first_print_layer_height) > EPSILON ||
            object->slicing_parameters().raft_layers() > 0)
            return false;
    if (printer_has_mixed_nozzle_sizes(m_config) || this->uses_multiple_nozzle_diameters())
        return false;
    return ! m_config.dithering_local_z_mode.value && used_mixed_filament_ids(*this).empty();
}

double Print::wipe_tower_mixed_layering_height() const
{
    double finest = 0.;
    for (const PrintObject *object : m_objects)
        if (const double height = object->slicing_parameters().layer_height; height > EPSILON && (finest == 0. || height < finest))
            finest = height;
    return finest;
}

// Orca: the layering a prime tower needs, all objects sharing their layers over the height they have in common.
// Mixed layer heights (design_mixed_layer_heights_tower.md): objects may differ in layer_height when no v1 exclusion
// applies; the tower then follows the finest object's layers (ToolOrdering::fill_wipe_tower_partitions()).
StringObjectException Print::validate_wipe_tower_layering() const
{
    if (m_objects.size() < 2)
        return {};
    // PR 1 / PR 3: objects whose layer_height or variable layer height profiles differ may share a plate tower when no v1
    // exclusion applies. Every other rule below stays; a plate whose objects share their layers runs it as before.
    const bool layering_differs = objects_layering_differs(*this);
    if (layering_differs)
        if (StringObjectException error = mixed_layering_tower_exclusion(*this); ! error.string.empty())
            return error;

    const SlicingParameters &slicing_params0 = m_objects.front()->slicing_parameters();
    for (size_t i = 1; i < m_objects.size(); ++ i) {
        const PrintObject       *object         = m_objects[i];
        // On a plate whose layering differs (and passed the exclusions above), the rest of the layering is compared
        // as if this object had the first one's layer_height.
        SlicingParameters slicing_params = object->slicing_parameters();
        if (layering_differs)
            slicing_params.layer_height = slicing_params0.layer_height;
        if (std::abs(slicing_params.first_print_layer_height - slicing_params0.first_print_layer_height) > EPSILON ||
            std::abs(slicing_params.layer_height             - slicing_params0.layer_height            ) > EPSILON)
            return {L("The prime tower requires that all objects have the same layer heights."), object, "initial_layer_print_height"};
        if (slicing_params.raft_layers() != slicing_params0.raft_layers())
            return {L("The prime tower requires that all objects are printed over the same number of raft layers."), object, "raft_layers"};
        // BBS: support gap can be multiple of object layer height, remove _L()
#if 0
        if (slicing_params0.gap_object_support != slicing_params.gap_object_support ||
            slicing_params0.gap_support_object != slicing_params.gap_support_object)
            return {L("The prime tower is only supported for multiple objects if they are printed with the same support_top_z_distance."), object};
#endif
        // Per-nozzle process P2 / Orca #17000: objects printed through nozzles of different sizes carry their
        // own nozzles' min / max layer height limits, which only clamp a variable layer height profile; the
        // layers the tower shares are compared by layer_height above and, for variable profiles, by
        // objects_layering_differs(). equal_layering() itself no longer compares the limits.
        if (!equal_layering(slicing_params, slicing_params0))
            return  { L("The prime tower requires that all objects are sliced with the same layer heights."), object };
    }

    // BBS: remove obsolete logics and _L()
    // The variable layer height comparison (all profiles equal to the tallest object's) used to follow here with the
    // error "The prime tower is only supported if all objects have the same variable layer height.". It is
    // objects_layering_differs() now: a plate it finds different is a mixed layering plate (PR 3), checked by
    // the exclusions above; any other plate passes it, as it did here.
    return {};
}

// Mixed color sublayer: the 1-based virtual (mixed) filament ids the plate's objects use - painted, per part or
// object, or as a feature filament of a region.
static std::vector<unsigned int> used_mixed_filament_ids(const Print &print)
{
    const size_t                num_physical = print.config().filament_diameter.size();
    const MixedFilamentManager &mgr          = print.mixed_filament_manager();
    std::vector<unsigned int>   ids;
    // EdgeSlicer print modes: Single / Copy / Mirror print one physical filament; paint and assignments are ignored.
    if (print.print_mode().forced())
        return ids;
    auto add = [&](int id) {
        if (id > 0 && mgr.is_mixed(unsigned(id), num_physical))
            ids.push_back(unsigned(id));
    };
    for (const PrintObject *object : print.objects()) {
        const ModelObject *mo = object->model_object();
        if (mo == nullptr)
            continue;
        if (mo->config.has("extruder"))
            add(mo->config.extruder());
        for (const ModelVolume *mv : mo->volumes)
            for (int id : mv->get_extruders())
                add(id);
        for (const auto &range : mo->layer_config_ranges)
            if (range.second.has("extruder"))
                add(range.second.option("extruder")->getInt());
        for (size_t region_id = 0; region_id < object->num_printing_regions(); ++region_id) {
            const PrintRegionConfig &rc = object->printing_region(region_id).config();
            add(rc.wall_filament.value);
            add(rc.sparse_infill_filament.value);
            add(rc.solid_infill_filament.value);
            // EdgeSlicer surface filaments (0 = the outer wall's).
            add(rc.outer_wall_filament.value);
            add(rc.top_surface_filament.value);
            add(rc.bottom_surface_filament.value);
            add(rc.ironing_filament.value);
        }
    }
    sort_remove_duplicates(ids);
    return ids;
}

// Mixed color sublayer checks (design_mixed_color_sublayer.md D7-D9): a Ratio row's components share one nozzle
// diameter. What the sub-layers cost is shown in the mixed filament dialog, not as a warning per filament.
static StringObjectException validate_mixed_color_sublayer(const Print &print)
{
    const PrintConfig          &cfg     = print.config();
    const MixedFilamentManager &mgr     = print.mixed_filament_manager();
    if (mixed_sublayer_legacy_mode(mgr.mixed_filaments(), cfg.enable_mixed_color_sublayer.value))
        return {};
    const size_t num_physical = cfg.filament_diameter.size();
    if (num_physical < 2)
        return {};
    std::vector<double> nozzle_by_filament(num_physical, 0.);
    for (size_t i = 0; i < num_physical; ++i)
        nozzle_by_filament[i] = nozzle_diameter_for_filament(cfg, unsigned(i + 1));

    for (unsigned int id : used_mixed_filament_ids(print)) {
        const MixedFilament *mf = mgr.mixed_filament_from_id(id, num_physical);
        if (mf == nullptr)
            continue;
        const bool gradient = mf->gradient_enabled && mf->component_a != mf->component_b;
        if (mixed_sublayer_effective_method(mf->sublayer_method, cfg.enable_mixed_color_sublayer.value,
                                            cfg.dithering_local_z_mode.value, gradient) != MixedSublayerMethod::Ratio)
            continue;
        const std::vector<MixedRatioComponent> components = mixed_ratio_components(*mf, num_physical);
        std::vector<unsigned int>              comp_ids;
        for (const MixedRatioComponent &c : components)
            comp_ids.push_back(c.extruder);
        const MixedDiameterMismatch mismatch = mixed_ratio_diameter_mismatch(comp_ids, nozzle_by_filament);
        if (mismatch.mismatch()) {
            StringObjectException err;
            err.string  = Slic3r::format(L("Mixed filament %1% mixes filaments %2% (%3% mm nozzle) and %4% (%5% mm nozzle). "
                                           "The filaments of a mixed color sublayer must print through the same nozzle diameter."),
                                         id, mismatch.filament_a, mismatch.diameter_a, mismatch.filament_b, mismatch.diameter_b);
            err.opt_key = "enable_mixed_color_sublayer";
            return err;
        }
        // P3 (D9): on a plate that merges layers of different nozzle diameters the passes split the merged band
        // heights (PrintObject::adapt_local_z_ratio_plan_to_merge_bands); a band no pass can split is reported by
        // the perimeter step.
    }
    return {};
}

// Orca: a tower is printed only on a tool change. When the parts themselves use one filament, the only
// tool changes can come from support printed with another filament, and only slicing tells whether
// there is any support at all.
bool Print::wipe_tower_certain_before_slicing() const
{
    if (! this->has_wipe_tower())
        return false;
    if (this->enable_timelapse_print() || this->consistent_layer_time_tower())
        return true;
    // Edge does not declare wrapping detection as a PrintConfig member; projects may still carry it.
    if (const auto *wrapping = m_config.option<ConfigOptionBool>("enable_wrapping_detection"); wrapping && wrapping->value) {
        const auto *area = m_config.option<ConfigOptionPoints>("wrapping_exclude_area");
        if (area == nullptr || area->values.size() > 2)
            return true;
    }
    std::vector<unsigned int> extruders = this->object_extruders();
    this->append_tool_change_extruders(extruders);
    sort_remove_duplicates(extruders);
    return extruders.size() > 1;
}

StringObjectException Print::validate(std::vector<StringObjectException> *warnings, Polygons* collison_polygons, std::vector<std::pair<Polygon, float>>* height_polygons) const
{
    // ORCA #14112: every check that finds a problem adds its own entry, so the plater can show all of them.
    auto add_warning = [warnings](StringObjectException w) {
        w.is_warning = true;
        if (warnings != nullptr)
            warnings->push_back(std::move(w));
    };
    auto warn = [&](std::string msg, std::string opt_key = "", const ObjectBase* object = nullptr) {
        StringObjectException w;
        w.string  = std::move(msg);
        w.opt_key = std::move(opt_key);
        w.object  = object;
        add_warning(std::move(w));
    };

    std::vector<unsigned int> extruders = this->extruders();
    unsigned int nozzles = m_config.nozzle_diameter.size();

    if (m_objects.empty())
        return {std::string()};

    if (extruders.empty())
        return { L("No extrusions under current settings.") };

    // Edge (consistent layer time, PR 2): say when the mode does nothing, or does it with a longer target.
    if (m_config.consistent_layer_time.value) {
        // The filaments as the export counts them (with the custom tool changes).
        const std::vector<unsigned int> clt_filaments = this->extruders(true);
        if (m_config.spiral_mode.value)
            warn(L("Consistent layer time is off in spiral vase mode."), "consistent_layer_time");
        else if (consistent_layer_time_wait_only(m_config, clt_filaments)) {
            // More than one filament, or by object (owner 2026-12-26): short layers wait, the speeds stay as with the mode off.
            const float       target    = consistent_layer_time_wait_target(m_config, clt_filaments);
            const bool        automatic = m_config.consistent_layer_time_target.value <= 0.;
            const std::string seconds   = float_to_string_decimal_point(target, 1);
            if (m_config.consistent_layer_time_wait.value == cltwOff)
                warn(L("Consistent layer time does nothing in this print: speeds are only evened out with one filament printed "
                       "by layer, and \"Wait for the rest\" is off."),
                     "consistent_layer_time_wait");
            else if (target <= 0.f)
                warn(L("Consistent layer time does nothing in this print: the automatic target only works with one filament "
                       "printed by layer, and no filament has a minimum layer time to use instead. Set a target layer time."),
                     "consistent_layer_time_target");
            else {
                if (m_config.print_sequence.value == PrintSequence::ByObject)
                    warn(Slic3r::format(L("Consistent layer time does not even out the speeds when printing by object. Layers shorter "
                                          "than %1% s wait beside the object instead."), seconds),
                         "consistent_layer_time");
                else if (m_config.consistent_layer_time_wait.value == cltwPrimeTower && this->has_wipe_tower())
                    warn(Slic3r::format(L("Consistent layer time does not even out the speeds with more than one filament. Layers shorter "
                                          "than %1% s wait over the prime tower instead."), seconds),
                         "consistent_layer_time");
                else
                    warn(Slic3r::format(L("Consistent layer time does not even out the speeds with more than one filament. Layers shorter "
                                          "than %1% s wait away from the print instead."), seconds),
                         "consistent_layer_time");
                if (automatic)
                    warn(Slic3r::format(L("Consistent layer time: the automatic target only works with one filament printed by layer. "
                                          "This print uses %1% s, the longest minimum layer time of its filaments. Set a target "
                                          "layer time to use another."), seconds),
                         "consistent_layer_time_target");
                else if (target > m_config.consistent_layer_time_target.value + 1e-3)
                    warn((boost::format(L("Consistent layer time uses a target of %1% s, the longest minimum layer time of the filaments "
                                          "in use, which is longer than the target layer time.")) % seconds)
                             .str(),
                         "consistent_layer_time_target");
            }
        } else if (consistent_layer_time_auto_refused_low_ram(m_config))
            // PR 7 (design 5.2): the automatic target buffers the whole print.
            warn(L("Consistent layer time: the automatic target layer time (0) is not available in Low RAM mode, so consistent "
                   "layer time does nothing. Set a target layer time."),
                 "consistent_layer_time_target");
        else {
            const float target = consistent_layer_time_effective_target(m_config, extruders);
            if (m_config.consistent_layer_time_target.value > 0. && target > m_config.consistent_layer_time_target.value + 1e-3)
                warn((boost::format(L("Consistent layer time uses a target of %1% s, the longest minimum layer time of the filaments "
                                      "in use, which is longer than the target layer time.")) %
                      float_to_string_decimal_point(target, 1))
                         .str(),
                     "consistent_layer_time_target");
            // PR 4: the time tower needs the prime tower switched on (design D8: never switched on for the user); with
            // sparse tower layers skipped or combined it is off too. PR 5: on either tower type.
            if (consistent_layer_time_tower_requested(m_config) && !this->consistent_layer_time_tower()) {
                if (!m_config.enable_prime_tower.value)
                    warn(L("Consistent layer time prints no time tower: \"Enable prime tower\" is off. Turn it on to use the "
                           "prime tower for the time a layer lacks."),
                         "enable_prime_tower");
                else if (wipe_tower_sparse_layers_skipped(m_config) || wipe_tower_sparse_layers_combined(m_config))
                    warn(L("Consistent layer time prints no time tower while the prime tower skips or combines sparse "
                           "layers. Turn \"No sparse layers\" and \"Combine sparse layers\" off to use it."),
                         wipe_tower_sparse_layers_skipped(m_config) ? "wipe_tower_no_sparse_layers" :
                                                                       "wipe_tower_sparse_layers_combination");
            }
            // PR 3: the wait over the prime tower needs one.
            if (m_config.consistent_layer_time_wait.value == cltwPrimeTower && !this->has_wipe_tower())
                warn(L("Consistent layer time waits away from the print: this print has no prime tower to wait over."),
                     "consistent_layer_time_wait");
            // PR 10: the extra sparse infill of short layers, when it is set and cannot act.
            if (const ConsistentLayerTimeInfillNotice notice = consistent_layer_time_infill_notice(*this); !notice.text.empty())
                warn(notice.text, notice.opt_key);
        }
    }

    // Ooze prevention does not act with single extruder multi-material or on a Bambu Lab printer (Bambu's own idle-nozzle
    // pre-cooling covers it); the G-code generator ignores it there. Refuse it here so an old project or preset that has
    // it on does not slice as if it did something: on a Bambu Lab printer always (H2D, H2D Pro, H2C and X2D keep SEMM 0),
    // and with single extruder multi-material only with the prime tower, as before. Several shipped non-Bambu processes
    // turn it on for SEMM single-nozzle printers (Lulzbot Taz Pro S, FELIX), which must keep slicing without a tower.
    if (m_config.ooze_prevention &&
        (this->is_BBL_printer() || (m_config.single_extruder_multi_material && this->has_wipe_tower())))
        return { L("Ooze prevention is not supported on this printer (single-extruder multi-material or Bambu Lab). "
                   "Turn off Process > Multimaterial > Ooze prevention > Enable."),
                 nullptr, "ooze_prevention" };

    // EdgeSlicer print modes: Single prints with the filament of its tool's slot, which the project must have.
    if (m_print_mode.mode == pmSingle && size_t(m_print_mode.filament) >= m_config.filament_diameter.size())
        return { Slic3r::format(_u8L("Single mode prints with tool %1%, but the project has no filament for that slot. "
                                     "Add filaments up to slot %2% or pick another tool."),
                                m_print_mode.tool, m_print_mode.tool + 1),
                 nullptr, "print_mode_tool" };
    // Copy / Mirror: the right nozzle's part fan follows the left one through a Klipper SET_FAN_SPEED line, which needs
    // the tool's fan name. Without it the copying nozzle prints with no part cooling.
    if (m_print_mode.copy_or_mirror() && print_mode_repeat_fan_name(m_print_mode, m_config).empty())
        warn(Slic3r::format(_u8L("%1% mode: the part fan of tool %2% will not run. Its fan is switched with a Klipper "
                                 "SET_FAN_SPEED command, which needs the Klipper G-code flavor and a part fan name for that tool."),
                            m_print_mode.mode == pmCopy ? _u8L("Copy") : _u8L("Mirror"), m_print_mode.tool),
             "tool_part_fan_name");

    // Orca #17655: the brim filament is a physical tool. The GUI lists only physical filaments for the option;
    // this guards loaded projects and the CLI against a mixed (virtual) slot.
    for (const PrintObject *object : m_objects)
        if (const int brim_filament = object->config().brim_filament_id.value;
            brim_filament > 0 && m_mixed_filament_mgr.is_mixed(unsigned(brim_filament), m_config.filament_diameter.size()))
            return { L("The brim filament cannot be a mixed filament."), object, "brim_filament_id" };

    if (StringObjectException err = validate_mixed_color_sublayer(*this); !err.string.empty())
        return err;

    // Orca #17645: wide crossing walls overlap over a large area at every crossing.
    // EdgeSlicer: only an explicit Crossing warns, as upstream. Default prints the same crossing walls on Grid,
    // Triangles, Tri-hexagon, Cubic and Quarter Cubic and does not warn.
    for (const PrintObject *object : m_objects)
        for (const PrintRegion &region : object->all_regions()) {
            const PrintRegionConfig &cfg = region.config();
            if (cfg.sparse_infill_strategy.value == InfillStrategy::Crossing && cfg.fill_multiline.value > 3 &&
                has_infill_strategy(cfg.sparse_infill_pattern.value) && cfg.sparse_infill_density.value > 0. &&
                cfg.sparse_infill_density.value < 100.) {
                // TRN %1% is the object name.
                warn(Slic3r::format(_u8L("The sparse infill of the object %1% uses the Crossing strategy with more than 3 lines. "
                                         "Its lines overlap over a large area at every crossing, which can over-extrude there "
                                         "and make the nozzle scrape the infill. Use the Non-crossing strategy or fewer lines."),
                                    object->model_object()->name),
                     "sparse_infill_strategy", object);
                break;
            }
        }

    // A height range (or a height colour pattern band) naming a filament the project does not have
    // is not printed with that filament (object_extruders() drops it). The slice is unchanged; the user is told.
    {
        const size_t total_filaments = m_mixed_filament_mgr.total_filaments(m_config.filament_diameter.size());
        for (const PrintObject *object : m_objects) {
            const ModelObject *mo = object->model_object();
            for (const auto &range : mo->layer_config_ranges) {
                if (!range.second.has("extruder"))
                    continue;
                const int value = range.second.option("extruder")->getInt();
                if (value > 0 && size_t(value) > total_filaments) {
                    char z[64];
                    std::snprintf(z, sizeof(z), "%g-%g", range.first.first, range.first.second);
                    warn("Height range " + std::string(z) + " mm of object \"" + mo->name + "\" uses filament " + std::to_string(value) +
                             ", but the project has only " + std::to_string(total_filaments) + " filaments; it cannot print with filament " + std::to_string(value) + ".",
                         "extruder", mo);
                }
            }
        }
    }

    // EdgeSlicer: support interface temperature (owner decisions D2-D4, 2026-11-14). Warn when the set
    // temperature is outside the interface filament's recommended range, and when it is not used.
    {
        const SupportInterfaceTemperatures &sit = m_support_interface_temperatures;
        const std::string                   deg = u8"°C";
        const auto *preset_ids = m_full_print_config.option<ConfigOptionStrings>("filament_settings_id");
        auto filament_name = [&](int filament) {
            std::string out = "filament " + std::to_string(filament + 1);
            if (preset_ids != nullptr && size_t(filament) < preset_ids->values.size() && !preset_ids->values[size_t(filament)].empty())
                out += " (" + preset_ids->values[size_t(filament)] + ")";
            return out;
        };
        for (const auto &[filament, temperature] : sit.temperatures) {
            const int low  = m_config.nozzle_temperature_range_low.values.empty() ? 0 : m_config.nozzle_temperature_range_low.get_at(filament);
            const int high = m_config.nozzle_temperature_range_high.values.empty() ? 0 : m_config.nozzle_temperature_range_high.get_at(filament);
            // A range of 0 / unset is skipped, as the filament tab's own check does.
            if (low <= 0 || high <= 0 || low > high || (temperature >= low && temperature <= high))
                continue;
            warn(Slic3r::format(L("The support interface temperature %1%%2% is outside the recommended range of %3%: %4%-%5%%2%."),
                                temperature, deg, filament_name(int(filament)), low, high),
                 "support_interface_nozzle_temperature");
        }
        for (const SupportInterfaceTemperatures::IgnoredEntry &e : sit.ignored) {
            std::string why;
            switch (e.reason) {
            case SupportInterfaceTemperatures::Ignored::NoInterfaceFilament:
                why = L("no single support interface filament is set");
                break;
            case SupportInterfaceTemperatures::Ignored::FilamentMatching:
                why = L("support filament matching picks the interface filament");
                break;
            case SupportInterfaceTemperatures::Ignored::PrintsModel:
                why = Slic3r::format(L("%1% also prints part of a model, so it keeps its own temperatures"), filament_name(e.filament));
                break;
            case SupportInterfaceTemperatures::Ignored::Conflict:
                why = Slic3r::format(L("another object already sets %1% to a different interface temperature"), filament_name(e.filament));
                break;
            }
            warn(Slic3r::format(L("The support interface temperature %1%%2% of object \"%3%\" is not used: %4%."), e.temperature, deg,
                                e.object, why),
                 "support_interface_nozzle_temperature");
        }
    }

    // ORCA #16719: a filament flow ratio of 0 makes GCode::_extrude divide 0 by 0 and write NaN (or a huge E)
    // into the G-code. Refuse it for every filament the plate prints, plus filament 1 when no flow variants
    // are active, because _extrude then scales and divides every extrusion by filament 1's ratio
    // (ResolvedFilamentFlow::uncached_flow_ratio). The division itself is unchanged for non-zero ratios.
    {
        const ConfigOptionFloats &flow_ratios    = m_config.filament_flow_ratio;
        const size_t              filament_count = flow_variant_filament_count(m_config);
        auto refuse_flow_ratio = [](unsigned int filament_id) {
            StringObjectException err;
            // TRN %1% is the filament number as shown in the filament list, starting from 1.
            err.string  = (boost::format(L("The flow ratio of filament %1% must be greater than 0.")) % (filament_id + 1)).str();
            err.opt_key = "filament_flow_ratio";
            return err;
        };
        if (!flow_ratios.values.empty()) {
            if (!filament_flow_variants_active(m_config) && !(flow_ratios.get_at(0) > 0.))
                return refuse_flow_ratio(0);
            // extruders(true): a filament reached only by a "Change filament" custom G-code also extrudes
            // (Fable review of #759; the other validate checks use the same list).
            for (unsigned int filament_id : this->extruders(true))
                if (filament_id < filament_count &&
                    !(get_value_at(m_config, flow_ratios, ConfigFlowDomain::Filament, filament_id) > 0.))
                    return refuse_flow_ratio(filament_id);
        }
    }

    if (m_config.print_sequence == PrintSequence::ByObject) {
        if (m_config.timelapse_type == TimelapseType::tlSmooth)
            return {L("Smooth mode of timelapse is not supported when \"by object\" sequence is enabled.")};

        //BBS: refine seq-print validation logic
        StringObjectException rod_warning;
        auto ret = sequential_print_clearance_valid(*this, collison_polygons, height_polygons, &rod_warning);
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_SEQ_PRINT;
            return ret;
        }
        if (StringObjectException skirt_error = by_object_combined_skirt_error(*this); !skirt_error.string.empty())
            return skirt_error;
        if (!rod_warning.string.empty())
            add_warning(rod_warning);
        if (std::string notice = this->by_object_custom_gcodes_notice(); !notice.empty())
            warn(std::move(notice), "print_sequence");
        // A single object printed by object can still build a tower: test it against the object (warning only).
        if (StringObjectException tower_warning = by_object_tower_clearance_warning(*this); !tower_warning.string.empty())
            add_warning(tower_warning);
        // Compacted by "No sparse layers", the head comes down to that tower beside the object, as by layer.
        ret = compacted_wipe_tower_clearance_valid(*this, collison_polygons, height_polygons);
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_SEQ_PRINT;
            return ret;
        }
        // Per-object prime towers: the copies that print without the tower the setting asks for (cap, no room, a
        // feature that does not combine with them, a printer without per-object towers yet). Warnings only; the same
        // notices are raised again when the towers are made (psWipeTower), for the preview and the CLI.
        if (m_config.prime_tower_per_object.value && this->printed_copies_count() > 1) {
            std::vector<std::string> notices;
            if (this->object_towers_requested())
                if (const std::string reason = this->object_towers_unsupported_reason(); !reason.empty())
                    notices.push_back(reason);
            append(notices, this->plan_object_towers().warnings);
            for (const std::string &notice : notices) {
                StringObjectException w;
                w.string     = notice;
                w.opt_key    = "prime_tower_per_object";
                w.is_warning = true;
                add_warning(std::move(w));
            }
        }
    }
    else {
        //BBS
        StringObjectException layer_warning;
        auto ret = layered_print_cleareance_valid(*this, warnings != nullptr ? &layer_warning : nullptr);
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT;
            return ret;
        }
        if (!layer_warning.string.empty())
            add_warning(layer_warning);

        // Orca: a compacted prime tower drags the nozzle back down to the plate on every toolchange, so
        // tall objects collide with it much like they do in sequential printing. Checking it here rather
        // than only during slicing is what lets the plater show the collision area and the height limit
        // while the plate is still being arranged.
        ret = compacted_wipe_tower_clearance_valid(*this, collison_polygons, height_polygons);
        if (!ret.string.empty()) {
            ret.type = STRING_EXCEPT_OBJECT_COLLISION_IN_LAYER_PRINT;
            return ret;
        }
    }

    {
        const ModelObject *offending = nullptr;
        std::string        reach_error = extruder_reach_error(*this, &offending);
        if (reach_error.empty())
            reach_error = this->rack_pin_conflict_error(&offending);
        if (!reach_error.empty())
            return { reach_error, offending, "" };
        // The prime tower is printed by the nozzles the used filaments are mapped to, so it has to be inside their reach too.
        reach_error = prime_tower_reach_error(*this);
        if (!reach_error.empty())
            return { reach_error, nullptr, "" };
    }

    if (m_config.spiral_mode) {
        size_t total_copies_count = 0;
        for (const PrintObject* object : m_objects)
            total_copies_count += object->instances().size();
        // #4043
        if (total_copies_count > 1 && m_config.print_sequence != PrintSequence::ByObject)
            return {L("Please select \"By object\" print sequence to print multiple objects in spiral vase mode."), nullptr, "spiral_mode"};
        // Side stabilizers are support-role layers the vase cannot carry (a layer with support is never
        // a spiral layer), supports on or off. The spiral settings dialog only clears Enable supports,
        // so with supports on this combination was reachable from a project or the CLI.
        for (const PrintObject* object : m_objects)
            if (object->has_stabilizers())
                return {L("Spiral vase mode can't be used with side stabilizers. Turn the stabilizers off or spiral vase mode off."), object, "stabilizer_supports"};
        for (const PrintObject* object : m_objects)
            if (object->has_fins())
                return {L("Spiral vase mode can't be used with support fins. Turn the fins off or spiral vase mode off."), object, "support_fins"};
        for (const PrintObject* object : m_objects)
            if (object->has_fin_walls())
                return {L("Spiral vase mode can't be used with fin walls. Turn the fin walls off or spiral vase mode off."), object, "support_fin_walls"};
        // Brim fins print as support layers too, which the vase cannot carry.
        for (const PrintObject* object : m_objects)
            if (object->has_brim_fins())
                return {L("Spiral vase mode can't be used with brim fins. Turn the brim fins off or spiral vase mode off."), object, "brim_fins"};
        // Orca #17143: the vase is refused for the filaments it prints, not for regions that merely differ.
        // A height range or modifier that only changes a speed or a wall setting splits the object into
        // regions that are not perimeter compatible, yet still prints one filament. object_extruders()
        // expands an Edge mixed (virtual) filament into its physical components, so a mixed filament
        // counts as more than one material here as well.
        for (const PrintObject *object : m_objects) {
            // Orca #17073 / #18065: painted all over, the object prints only its painted filaments, not its own one.
            // A painted mixed filament counts as its physical components, as object_extruders() counts it.
            std::vector<unsigned int> used_filament_ids;
            if (this->append_painted_everywhere_extruders(object->config(), *object->model_object(), used_filament_ids)) {
                sort_remove_duplicates(used_filament_ids);
                m_mixed_filament_mgr.expand_0based_extruder_ids(used_filament_ids, m_config.filament_diameter.size());
            }
            if (used_filament_ids.empty())
                used_filament_ids = object->object_extruders();
            if (used_filament_ids.size() > 1)
                return {L("The spiral vase mode does not work when an object contains more than one materials."), object, "spiral_mode"};
        }
        // Orca #17240: enabling spiral vase mode in the GUI resets these keys in the global config only, so an
        // object, part or height range can still override them. Layers with infill or more than one wall are
        // printed without spiralizing.
        for (const PrintObject *object : m_objects) {
            for (size_t region_id = 0; region_id < object->num_printing_regions(); ++region_id) {
                const PrintRegionConfig &cfg = object->printing_region(region_id).config();
                const char *opt_key = cfg.sparse_infill_density.value > 0. ? "sparse_infill_density" :
                                      cfg.wall_loops.value > 1             ? "wall_loops" :
                                      cfg.top_shell_layers.value > 0       ? "top_shell_layers" : nullptr;
                if (opt_key != nullptr) {
                    // TRN %1% is the object name.
                    warn(Slic3r::format(_u8L("Spiral vase mode needs no sparse infill, one wall loop and no top shell layers, "
                                             "but the object %1% uses other values, so it will not print as a continuous spiral."),
                                        object->model_object()->name),
                         opt_key, object);
                    break;
                }
            }
        }
    }

    // Must run before the checks below that generate the layers: a zero layer height never reaches the top.
    // Orca #17313 / Bambu #12969.
    for (const PrintObject *object : m_objects)
        if (object->config().layer_height.value < EPSILON)
            return {L("Layer height must be greater than zero."), object, "layer_height"};

    // Owner report 2026-12-01 (H2D 0.8 + 0.2): with several nozzle sizes the layer height is the base layer. The finest nozzle
    // prints it as it is, so it belongs in that nozzle's range; a bigger nozzle merges whole base layers into slabs inside its
    // own range (AdaptiveLayerMerge). Warn where either does not hold. Nothing here changes the G-code.
    {
        std::vector<double> base_heights;
        for (const PrintObject *object : m_objects)
            base_heights.push_back(object->config().layer_height.value);
        sort_remove_duplicates(base_heights);
        for (double base : base_heights) {
            bool warned = false;
            for (const MixedPlateLayerHeightIssue &issue : mixed_plate_layer_height_issues(m_config, extruders, base)) {
                const std::string height = float_to_string_decimal_point(base);
                const std::string nozzle = float_to_string_decimal_point(issue.nozzle_diameter);
                const std::string lo     = float_to_string_decimal_point(issue.range.min_height);
                const std::string hi     = float_to_string_decimal_point(issue.range.max_height);
                if (issue.finest)
                    // TRN %1% layer height, %2% filament number, %3% nozzle size, %4%-%5% its layer height range (all mm).
                    warn(Slic3r::format(_u8L("The layer height %1% mm is outside the range of the finest nozzle on this plate: filament %2% "
                                             "prints with a %3% mm nozzle, whose layer height range is %4%-%5% mm. With several nozzle sizes "
                                             "the plate's layer height is the finest nozzle's, and the bigger nozzles print whole multiples of it. "
                                             "Set the plate's layer height inside %4%-%5% mm (a process for the %3% mm nozzle)."),
                                        height, issue.filament_id, nozzle, lo, hi),
                         "layer_height");
                else
                    // TRN %1% filament number, %2% nozzle size, %3%-%4% its layer height range, %5% the plate's layer height (all mm).
                    warn(Slic3r::format(_u8L("Filament %1% prints with a %2% mm nozzle, whose layer height range is %3%-%4% mm, but no whole "
                                             "number of %5% mm layers fits in it, so that nozzle prints outside its range. Choose a plate "
                                             "layer height that divides into %3%-%4% mm."),
                                        issue.filament_id, nozzle, lo, hi, height),
                         "layer_height");
                warned = true;
            }
            if (warned)
                break;
        }
    }

    // Owner hand test 2026-12-02: apply() sized the first layer for the bigger nozzle that alone prints on the bed.
    if (m_mixed_bed_first_layer.raised())
        // TRN %1% the plate's first layer height, %2% the raised height, %3% nozzle size, %4% the finest nozzle size (all mm).
        warn(Slic3r::format(_u8L("The first layer prints at %2% mm instead of %1% mm: only the %3% mm nozzle prints on the bed, "
                                 "and a %1% mm layer is too thin for it to stick. The %4% mm nozzle starts above the first layer."),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.original),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.height),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.nozzle_diameter),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.finest_nozzle)),
             "initial_layer_print_height");
    else if (m_mixed_bed_first_layer.thin_nozzle > 0. && m_mixed_bed_first_layer.thin_shared_region)
        // TRN %1% first layer height, %2% filament number, %3% its nozzle size, %4% the other nozzle size (all mm).
        warn(Slic3r::format(_u8L("Filament %2% prints the %1% mm first layer with a %3% mm nozzle, which is too thin for that "
                                 "nozzle to stick well. It shares a part on the bed with a %4% mm nozzle (walls on one, infill on the "
                                 "other), so that part gets no thicker first slab. Print the bottom of that part with one nozzle size, "
                                 "or change the layer or first layer height."),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.original), m_mixed_bed_first_layer.thin_nozzle_filament,
                            float_to_string_decimal_point(m_mixed_bed_first_layer.thin_nozzle),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.finest_nozzle)),
             "initial_layer_print_height");
    else if (m_mixed_bed_first_layer.thin_nozzle > 0.)
        // TRN %1% first layer height, %2% filament number, %3% its nozzle size, %4% the finest nozzle size (all mm).
        warn(Slic3r::format(_u8L("Filament %2% prints the %1% mm first layer with a %3% mm nozzle, which is too thin for that "
                                 "nozzle to stick well, and no whole number of layers from the bed makes a first slab inside its range. The %4% mm "
                                 "nozzle prints on or just above the bed, so the first layer stays at its height. Print the bottom of the "
                                 "model with one nozzle size, or change the layer or first layer height."),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.original), m_mixed_bed_first_layer.thin_nozzle_filament,
                            float_to_string_decimal_point(m_mixed_bed_first_layer.thin_nozzle),
                            float_to_string_decimal_point(m_mixed_bed_first_layer.finest_nozzle)),
             "initial_layer_print_height");

    // Cache of layer height profiles for checking:
    // 1) Whether all layers are synchronized if printing with wipe tower and / or unsynchronized supports.
    // 2) Whether layer height is constant for Organic supports.
    // 3) Whether build volume Z is not violated.
    std::vector<std::vector<coordf_t>> layer_height_profiles;
    auto layer_height_profile = [this, &layer_height_profiles](const size_t print_object_idx) -> const std::vector<coordf_t>& {
        const PrintObject       &print_object = *m_objects[print_object_idx];
        if (layer_height_profiles.empty())
            layer_height_profiles.assign(m_objects.size(), std::vector<coordf_t>());
        std::vector<coordf_t>   &profile      = layer_height_profiles[print_object_idx];
        if (profile.empty())
            PrintObject::update_layer_height_profile(*print_object.model_object(), print_object.slicing_parameters(), profile, &print_object);
        return profile;
    };

    // Checks that the print does not exceed the max print height
    for (size_t print_object_idx = 0; print_object_idx < m_objects.size(); ++ print_object_idx) {
        const PrintObject &print_object = *m_objects[print_object_idx];
        //FIXME It is quite expensive to generate object layers just to get the print height!
        if (auto layers = generate_object_layers(print_object.slicing_parameters(), layer_height_profile(print_object_idx), print_object.config().precise_z_height.value);
            !layers.empty()) {

            // The object layers start above the raft. generate_object_layers() already applies
            // Z shrinkage, so compare that compensated height (plus raft) to printable_height
            // once; dividing the limit by the shrinkage counted it twice (Orca #16313).
            const double raft_z                   = print_object.slicing_parameters().object_print_z_min;
            const double effective_max_z          = raft_z + layers.back();
            const double uncompensated_max_z      = print_object.slicing_parameters().object_print_z_uncompensated_max;
            const double shrinkage_compensation_z = this->shrinkage_compensation().z();

            if (shrinkage_compensation_z != 1. && effective_max_z > this->config().printable_height + EPSILON &&
                uncompensated_max_z <= this->config().printable_height + EPSILON) {
                // The object exceeds the maximum build volume height because of shrinkage compensation.
                return StringObjectException{
                    Slic3r::format(_u8L("While the object %1% itself fits the build volume, it exceeds the maximum build volume height because of material shrinkage compensation."), print_object.model_object()->name),
                    print_object.model_object(),
                    ""
                };
            } else if (effective_max_z > this->config().printable_height + EPSILON) {
                // Test whether the last slicing plane is below or above the print volume.
                return StringObjectException{
                    raft_z + 0.5 * (layers[layers.size() - 2] + layers.back()) > this->config().printable_height + EPSILON ?
                    Slic3r::format(_u8L("The object %1% exceeds the maximum build volume height."), print_object.model_object()->name) :
                    Slic3r::format(_u8L("While the object %1% itself fits the build volume, its last layer exceeds the maximum build volume height."), print_object.model_object()->name) +
                    " " + _u8L("You might want to reduce the size of your model or change current print settings and retry."),
                    print_object.model_object(),
                    ""
                };
            }
        }
    }

    // Custom layering is not allowed for tree supports as of now.
    for (size_t print_object_idx = 0; print_object_idx < m_objects.size(); ++ print_object_idx)
        if (const PrintObject &print_object = *m_objects[print_object_idx];
            print_object.has_support_material() && is_tree(print_object.config().support_type.value) && (print_object.config().support_style.value == smsTreeOrganic || 
                // Orca: use organic as default
                print_object.config().support_style.value == smsDefault) &&
            print_object.model_object()->has_custom_layering()) {
            if (const std::vector<coordf_t> &layers = layer_height_profile(print_object_idx); ! layers.empty())
                if (! check_object_layers_fixed(print_object.slicing_parameters(), layers))
                    return {_u8L("Variable layer height is not supported with Organic supports.") };
        }

    // H2 preload: the pre-changes purge into the prime tower, so refuse the combination up front
    // rather than silently doing nothing. Points the user at enable_prime_tower.
    // Not for a plate printed in one filament: there is nothing to preload, and normalize_fdm_2 turns the
    // tower off for it, so the check refused every such plate, asking for the tower the user had enabled.
    if (m_config.preload_all_filaments.value && !m_config.enable_prime_tower.value && extruders.size() > 1)
        return {L("\"Preload all filaments\" requires the prime tower: every filament is loaded and purged into it "
                  "on the first layer. Enable the prime tower, or turn \"Preload all filaments\" off."),
                nullptr, "enable_prime_tower"};

    // Per-nozzle process P2 (design D10): a Bambu printer (H2D / H2C / X2D) printing through left and right nozzles of
    // different diameters slices like any mixed job, but whether its firmware accepts such a third-party slice is
    // not documented and not yet confirmed on hardware. Say so plainly instead of refusing.
    // The H2D (and H2D Pro) prints such jobs without a firmware block (owner hand test 2026-12-03), so it is not warned.
    const bool h2d_family = m_config.printer_model.value.rfind("Bambu Lab H2D", 0) == 0;
    if (this->is_BBL_printer() && ! h2d_family && ! m_objects.empty() && nozzles >= 2) {
        double first_used = -1.;
        bool   mixed_used = false;
        for (unsigned int extruder_idx : extruders) {
            const double d = nozzle_diameter_for_filament(m_config, extruder_idx + 1);
            if (first_used < 0.)
                first_used = d;
            else if (std::abs(d - first_used) > EPSILON)
                mixed_used = true;
        }
        if (mixed_used)
            warn(L("Experimental: this print uses left and right nozzles of different diameters. Bambu firmware support for "
                   "this is not confirmed. Do a small test print first and watch the first layers."), "nozzle_diameter");
    }

    // Per-nozzle process P4: rack nozzle sizes (H2C) that cannot be honoured refuse the slice; per-nozzle filament
    // values that cannot be read, and filaments sharing a tool (the G-code then keeps naming each filament's own
    // tool), are reported.
    if (! m_objects.empty()) {
        if (std::string rack_error = validate_rack_nozzle_diameters(m_config, extruders); ! rack_error.empty())
            return { rack_error, nullptr, "extruder_rack_nozzle_diameter" };
        if (has_mixed_rack_diameters(m_config))
            warn(L("Experimental: this printer's nozzle rack holds nozzles of different diameters. Each filament prints with the "
                   "rack nozzle size set for it. Bambu firmware support for this is not confirmed."), "extruder_rack_nozzle_diameter");
        std::vector<std::string> variant_errors;
        for (const std::string &text : m_config.filament_nozzle_variants.values)
            parse_filament_nozzle_variants(text, &variant_errors);
        for (const std::string &key_value : m_config.filament_nozzle_variants.values)
            for (const FilamentNozzleVariant &variant : parse_filament_nozzle_variants(key_value))
                for (const auto &kv : variant.values)
                    if (! is_filament_nozzle_variant_key(kv.first))
                        variant_errors.push_back(Slic3r::format(_u8L("\"%1%\" is not a filament value"), kv.first));
        if (! variant_errors.empty())
            warn(std::string(L("Some per-nozzle filament values were ignored: ")) + variant_errors.front(), "filament_nozzle_variants");
        bool shared_tool = false;
        filament_output_tools(m_config, extruders, &shared_tool);
        if (shared_tool)
            warn(L("Two filaments are set to print on the same nozzle. The G-code names each filament's own tool, so map "
                   "the filaments to that nozzle when you send the print."), "filament_nozzle_assignment");
    }

    // Edge (U1 tower pre-cool, D6): the switch and a precooling target are set on a tool changer, but the tower pre-cool
    // cannot act (WipeTower2::tower_precool_target(): it needs ooze prevention, and the prime tower to cool on).
    if (m_config.enable_pre_heating.value && extruders.size() > 1 && tower_precool_printer(m_config, this->is_BBL_printer()) &&
        std::any_of(extruders.begin(), extruders.end(), [this](unsigned int e) {
            return !m_config.filament_pre_cooling_temperature.values.empty() && m_config.filament_pre_cooling_temperature.get_at(e) > 0;
        })) {
        std::vector<std::string> missing;
        if (!m_config.ooze_prevention.value)
            missing.emplace_back(_u8L("Ooze prevention (Process > Multimaterial)"));
        if (!this->has_wipe_tower())
            missing.emplace_back(_u8L("the prime tower"));
        if (!missing.empty())
            warn(Slic3r::format(_u8L("Enable pre-heating and a filament precooling target are set, but the outgoing tool is not "
                                     "pre-cooled on the prime tower without %1%."),
                                missing.size() == 1 ? missing.front() : missing.front() + _u8L(" and ") + missing.back()),
                 m_config.ooze_prevention.value ? "enable_prime_tower" : "ooze_prevention");
    }

    // Edge (tower cool phase 3, D14): one notice per filament whose computed cool-down on the tower is cut by
    // tower_precool_max_time (the first layer's temperature too, where it is higher).
    if (m_config.enable_pre_heating.value && extruders.size() > 1 && this->has_wipe_tower() &&
        tower_precool_printer(m_config, this->is_BBL_printer())) {
        for (unsigned int e : extruders) {
            const int target = WipeTower2::tower_precool_target(m_config, e);
            if (target <= 0)
                continue;
            float needed = 0.f, capped = 0.f;
            int   from   = 0;
            for (int temp : { int(get_value_at(m_config, m_config.nozzle_temperature, ConfigFlowDomain::Filament, e)),
                              int(get_value_at(m_config, m_config.nozzle_temperature_initial_layer, ConfigFlowDomain::Filament, e)) }) {
                float n = 0.f;
                const float c = WipeTower2::tower_precool_dwell(m_config, e, temp, &n);
                if (n > needed) {
                    needed = n;
                    capped = c;
                    from   = temp;
                }
            }
            if (needed > capped + 0.05f)
                warn(Slic3r::format(_u8L("Filament %1%: cooling from %2% °C to its precooling target on the prime tower needs "
                                         "about %3% s at the hotend cooling rate; it is limited to %4% s (Maximum tower "
                                         "cool-down time), so the tool may not reach the target before it is put away."),
                                    e + 1, from, int(std::lround(needed)), int(std::lround(capped))),
                     "tower_precool_max_time");
        }
    }

    if (this->has_wipe_tower() && ! m_objects.empty()) {
        // Make sure all extruders use same diameter filament.
        // 10 % tolerance is used for filaments.
        // Mixed nozzle sizes (per-nozzle P2): both prime towers lay each tool's ramming and purge at that
        // tool's own width (nozzle x 1.25) and keep one structure width for the footprint, the wall, the
        // brim and the sparse fill (WipeTower2: FOrca 0b1f80cd22, AGPL-3.0; WipeTower: the same design,
        // Edge's own), so mixed nozzle diameters no longer refuse the tower.
        double first_filament_diam = m_config.filament_diameter.get_at(extruders.front());
        for (const auto& extruder_idx : extruders) {
            double filament_diam = m_config.filament_diameter.get_at(extruder_idx);
            if (std::abs((filament_diam - first_filament_diam) / first_filament_diam) > 0.1) {
                warn(L("Different filament diameters may not work well when the prime tower is enabled. "
                       "It's very experimental, so please proceed with caution."), "filament_diameter");
                break;
            }
        }

        // Mixed nozzle diameters (H3C rack, H2D/X2D with unequal nozzles): the objects' layers merge into slabs per nozzle
        // (AdaptiveLayerMerge), and since PR-C so does the Type 1 tower on a rack printer (H3C; Bambu Studio 2.9.1's merged
        // ladder). The tower still purges every filament at the plate's layer height where that ladder does not run: the
        // Type 2 tower (non-Bambu printers), a printer without the rack (H2D / X2D / H2C, lead decision on review #1072), a
        // tower whose sparse layers are skipped, and smooth timelapse, which needs the tower on every layer. Warn there when that
        // height is outside the layer height range of a nozzle that purges into the tower. Owner 2026-12-02 (option B): a plate
        // with a bed slab (as estimated before slicing) runs the slab tower on every printer.
        const bool tower_ladder_off = this->wipe_tower_type() == WipeTowerType::Type2 ||
                                      (! hotend_as_extruder(m_config) && ! m_mixed_bed_first_layer.bed_slab &&
                                       ! m_mixed_bed_first_layer.raised()) ||
                                      wipe_tower_sparse_layers_skipped(m_config) || m_config.timelapse_type.value == TimelapseType::tlSmooth ||
                                      this->consistent_layer_time_tower();
        if (tower_ladder_off && extruders.size() > 1 && has_multiple_used_nozzle_diameters(m_config, extruders)) {
            std::vector<double> tower_heights;
            for (const PrintObject *object : m_objects)
                tower_heights.push_back(object->config().layer_height.value);
            sort_remove_duplicates(tower_heights);
            bool warned = false;
            for (unsigned int filament : extruders) {
                const AdaptiveLayerHeightRange range = adaptive_layer_height_range_for_nozzle(m_config, filament + 1, extruders);
                if (range.max_height <= EPSILON)
                    continue;
                for (double height : tower_heights) {
                    if (range.contains(height))
                        continue;
                    warn(Slic3r::format(L("The prime tower prints every filament at the layer height of %1% mm. Filament %2% prints with a "
                                          "%3% mm nozzle, whose layer height range is %4%-%5% mm. Its prime tower lines may be weak "
                                          "and the tower may lean or fall. With \"No sparse layers\", smooth timelapse, a non-Bambu "
                                          "prime tower or a printer without a nozzle rack the tower is not planned in slabs per nozzle: use a layer height inside every "
                                          "nozzle's range, or check the tower in a test print."),
                                        float_to_string_decimal_point(height), filament + 1,
                                        float_to_string_decimal_point(nozzle_diameter_for_filament(m_config, filament + 1)),
                                        float_to_string_decimal_point(range.min_height), float_to_string_decimal_point(range.max_height)),
                         "layer_height");
                    warned = true;
                    break;
                }
                if (warned)
                    break;
            }
        }

        if (! m_config.use_relative_e_distances)
            return { L("The Wipe Tower is currently only supported with the relative extruder addressing (use_relative_e_distances=1).") };
            
#if 0
        if (m_config.gcode_flavor != gcfRepRapSprinter && m_config.gcode_flavor != gcfRepRapFirmware &&
            m_config.gcode_flavor != gcfRepetier && m_config.gcode_flavor != gcfMarlinLegacy && m_config.gcode_flavor != gcfMarlinFirmware)
            return { L("The prime tower is currently only supported for the Marlin, RepRap/Sprinter, RepRapFirmware and Repetier G-code flavors.")};

        if ((m_config.print_sequence == PrintSequence::ByObject) && extruders.size() > 1)
            return { L("The prime tower is not supported in \"By object\" print."), nullptr, "enable_prime_tower" };

        // BBS: When prime tower is on, object layer and support layer must be aligned. So support gap should be multiple of object layer height.
        for (size_t i = 0; i < m_objects.size(); i++) {
            const PrintObject* object = m_objects[i];
            const SlicingParameters& slicing_params = object->slicing_parameters();
            if (object->config().adaptive_layer_height) {
                return  { L("The prime tower is not supported when adaptive layer height is on. It requires that all objects have the same layer height."), object, "adaptive_layer_height" };
            }

            if (!object->config().enable_support)
                continue;

            double gap_layers = slicing_params.gap_object_support / slicing_params.layer_height;
            if (gap_layers - (int)gap_layers > EPSILON) {
                return {L("The prime tower requires \"support gap\" to be multiple of layer height."), object};
            }
        }
#endif

        // Orca: the objects only have to share their layers when the tower is printed. When that depends on
        // the support slicing generates, _make_wipe_tower() checks it once the tool changes are known.
        if (m_objects.size() > 1 && this->wipe_tower_certain_before_slicing())
            if (StringObjectException error = this->validate_wipe_tower_layering(); ! error.string.empty())
                return error;
    }

    // U1 multiACE (docs/wiki/U1-multiACE.md): the printer feeds tools T4 and up into whichever head it picks, so each tool must
    // exist in the printer preset's tool list, and every head must carry the same nozzle size (the line widths are cut for one).
    if (const size_t tools = virtual_tool_count(m_config); tools > 0) {
        for (unsigned int filament : extruders)
            if (filament >= tools)
                // TRN %1% is a filament number, %2% the number of tools the printer has, %3% the last tool (T19).
                return { Slic3r::format(_u8L("Filament %1% has no tool on this printer: its profile has %2% tools (T0 to T%3%). "
                                             "Print with at most %2% filaments."),
                                        filament + 1, tools, tools - 1) };
        const std::vector<double> &sizes = m_config.nozzle_diameter.values;
        if (std::any_of(sizes.begin(), sizes.end(), [&sizes](double d) { return std::abs(d - sizes.front()) > EPSILON; }))
            return { _u8L("Tools T4 and up can print on any head, so this printer profile needs the same nozzle size on every head. "
                          "Set all heads to one size, or use the printer profile without multiACE."),
                     nullptr, "nozzle_diameter" };
    }

    // Per-nozzle process P8: a tool that prints and has no process for its nozzle size (the plate's is made for another
    // size, and the printer has no system process for this one) is refused, naming the tool.
    if (!m_config.nozzle_process_missing.values.empty())
        for (unsigned int filament : extruders) {
            const size_t e = nozzle_for_filament(m_config, filament + 1);
            const auto  &missing = m_config.nozzle_process_missing.values;
            if (std::find(missing.begin(), missing.end(), int(e) + 1) != missing.end() && nozzle_filament_group_id(m_config, filament + 1).empty())
                return { nozzle_process_missing_error(m_config, e) };
        }
    // Per-nozzle process P9: likewise a rack nozzle size that prints, naming it ("Right 0.6").
    if (!m_config.nozzle_slot_process_missing.values.empty())
        for (unsigned int filament : extruders) {
            const std::string id = nozzle_filament_group_id(m_config, filament + 1);
            if (id.empty())
                continue;
            const auto &missing = m_config.nozzle_slot_process_missing.values;
            if (std::find(missing.begin(), missing.end(), id) != missing.end())
                return { nozzle_size_group_missing_error(m_config, nozzle_for_filament(m_config, filament + 1),
                                                         nozzle_diameter_for_filament(m_config, filament + 1)) };
        }

	{
        // Mixed nozzle sizes (Phase 1): `extruders` holds 0-based FILAMENT indices. The diameter a
        // filament prints at is the diameter of the nozzle it is loaded into, which on a machine with
        // more filaments than nozzles is only known through filament_map - indexing nozzle_diameter
        // by the filament number silently returned the first nozzle for every filament past the last.
        auto nozzle_dmr_of_filament0 = [this](unsigned int filament_id_0based) -> double {
            return nozzle_diameter_for_filament(m_config, filament_id_0based + 1);
        };
		// Find the smallest used nozzle diameter and the number of unique nozzle diameters.
		double min_nozzle_diameter = std::numeric_limits<double>::max();
		double max_nozzle_diameter = 0;
		for (unsigned int extruder_id : extruders) {
			double dmr = nozzle_dmr_of_filament0(extruder_id);
			min_nozzle_diameter = std::min(min_nozzle_diameter, dmr);
			max_nozzle_diameter = std::max(max_nozzle_diameter, dmr);
		}
        (void)max_nozzle_diameter;

        // BBS: remove L()
#if 0
        // We currently allow one to assign extruders with a higher index than the number
        // of physical extruders the machine is equipped with, as the Printer::apply() clamps them.
        unsigned int total_extruders_count = m_config.nozzle_diameter.size();
        for (const auto& extruder_idx : extruders)
            if ( extruder_idx >= total_extruders_count )
                return {L("One or more object were assigned an extruder that the printer does not have.")};
#endif

        // Mixed nozzle sizes (Phase 1b): the bounds are measured against the diameter of the nozzle
        // that prints THIS feature, not against the whole print's smallest/largest nozzle. On a
        // single-diameter machine every caller passes the same number the old code used, so this is
        // a no-op there.
        auto validate_extrusion_width = [](double extrusion_width, double nozzle_diameter, double layer_height, std::string &err_msg) -> bool {
            if (extrusion_width == 0) {
                // Default "auto-generated" extrusion width is always valid.
            } else if (extrusion_width <= layer_height) {
                err_msg = L("Too small line width");
                return false;
            } else if (extrusion_width > nozzle_diameter * MAX_LINE_WIDTH_MULTIPLIER) {
                err_msg = L("Too large line width");
                return false;
            }
            return true;
        };

        // Mixed nozzle sizes (Phase 1c): a feature may not ask its own nozzle for a line wider than
        // MAX_FEATURE_WIDTH_TO_NOZZLE_RATIO x that nozzle. Nothing checked this before: the only
        // upper bound was 5 x the COARSEST nozzle of the print, so a 0.62 mm outer wall routed to a
        // 0.2 mm head sliced silently. The message names the feature and the filament so the user
        // knows which of the two to change.
        // Per-nozzle process P8 (owner design E): on a printer with several nozzles a width error names the tool and its size,
        // and its jump link ("key@T2") opens that tool's process.
        // H3C: a single extruder whose rack holds several sizes names its size tools ("T1 0.8") too.
        const bool several_nozzles = m_config.nozzle_diameter.values.size() >= 2 || supports_nozzle_processes(m_config);
        // P9: a filament on a rack slot names the slot ("Right slot 3") and jumps to it ("key@T2.3").
        auto tool_of_filament = [this](unsigned int filament_id) { return nozzle_filament_tool_name(m_config, std::max(filament_id, 1u)); };
        auto tool_opt_key = [this, several_nozzles](const char *opt_key, unsigned int filament_id) {
            return several_nozzles ? std::string(opt_key) + "@" + nozzle_filament_tool_id(m_config, std::max(filament_id, 1u)) :
                                     std::string(opt_key);
        };
        auto width_error = [&tool_of_filament, several_nozzles](const std::string &generic, const char *opt_key, unsigned int filament_id, double width,
                                                                 double nozzle_diameter, double layer_height) -> std::string {
            if (!several_nozzles)
                return generic;
            const ConfigOptionDef *def = print_config_def.get(opt_key);
            char buf_w[32], buf_n[32], buf_h[32];
            snprintf(buf_w, sizeof(buf_w), "%g", std::round(width * 1000.) / 1000.);
            snprintf(buf_n, sizeof(buf_n), "%g", std::round(nozzle_diameter * 1000.) / 1000.);
            snprintf(buf_h, sizeof(buf_h), "%g", std::round(layer_height * 1000.) / 1000.);
            const std::string label = def ? def->label : std::string(opt_key);
            if (width <= layer_height)
                return (boost::format(L("%1% has a %2% mm nozzle; its %3% of %4% mm is not wider than the layer height %5% mm. Widen it in %1%'s process, or lower the layer height on Plate."))
                        % tool_of_filament(filament_id) % buf_n % label % buf_w % buf_h).str();
            return (boost::format(L("%1% has a %2% mm nozzle; its %3% of %4% mm is too wide for it. Narrow it in %1%'s process, or change %1%'s nozzle."))
                    % tool_of_filament(filament_id) % buf_n % label % buf_w).str();
        };
        auto validate_feature_width_vs_nozzle = [this, &tool_of_filament](const char *opt_key, unsigned int filament_id, double extrusion_width, double nozzle_diameter, std::string &err_msg) -> bool {
            if (extrusion_width <= 0. || nozzle_diameter <= 0.)
                return true;
            if (extrusion_width <= nozzle_diameter * MAX_FEATURE_WIDTH_TO_NOZZLE_RATIO + EPSILON)
                return true;
            const ConfigOptionDef *def = print_config_def.get(opt_key);
            char buf_w[32], buf_n[32], buf_k[32];
            snprintf(buf_w, sizeof(buf_w), "%.3f", extrusion_width);
            snprintf(buf_n, sizeof(buf_n), "%.2f", nozzle_diameter);
            snprintf(buf_k, sizeof(buf_k), "%.1f", double(MAX_FEATURE_WIDTH_TO_NOZZLE_RATIO));
            err_msg = (boost::format(L("Line width of %1% (%2% mm) is more than %3% x the diameter of the nozzle that prints it "
                                       "(filament %4%, nozzle %5% mm). Reduce the line width, or print this feature with a coarser nozzle."))
                       % (def ? def->label : std::string(opt_key)) % buf_w % buf_k % filament_id % buf_n).str();
            // P8: name the tool too.
            if (m_config.nozzle_diameter.values.size() >= 2)
                err_msg += " (" + tool_of_filament(filament_id) + ")";
            return false;
        };
        for (PrintObject *object : m_objects) {
            if (object->has_support_material()) {
                // BBS: remove useless logics and L()
#if 0
				if ((object->config().support_filament == 0 || object->config().support_interface_filament == 0) && max_nozzle_diameter - min_nozzle_diameter > EPSILON) {
                    // The object has some form of support and either support_filament or support_interface_filament
                    // will be printed with the current tool without a forced tool change. Play safe, assert that all object nozzles
                    // are of the same diameter.
                    return {L("Printing with multiple extruders of differing nozzle diameters. "
                           "If support is to be printed with the current filament (support_filament == 0 or support_interface_filament == 0), "
                           "all nozzles have to be of the same diameter."), object, "support_filament"};
                }
#endif

                // BBS
#if 0
                if (this->has_wipe_tower() && object->config().independent_support_layer_height) {
                    return {L("The prime tower requires that support has the same layer height with object."), object, "support_filament"};
                }
#endif

                // Prusa: Fixing crashes with invalid tip diameter or branch diameter
                // https://github.com/prusa3d/PrusaSlicer/commit/96b3ae85013ac363cd1c3e98ec6b7938aeacf46d
                if (is_tree(object->config().support_type.value)) {
                    if (object->config().support_style == smsTreeOrganic ||
                        // Orca: use organic as default
                        object->config().support_style == smsDefault) {

                        // Orca: check the support wall count and the base pattern
                        if (object->config().tree_support_wall_count > 1 &&
                            object->config().support_base_pattern != SupportMaterialPattern::smpNone &&
                            object->config().support_base_pattern != SupportMaterialPattern::smpDefault)
                            warn(L("For Organic supports, two walls are supported only with the Hollow/Default base pattern."), "support_base_pattern");

                        // Orca: check if the Lightning base pattern selected
                        if (object->config().support_base_pattern == SupportMaterialPattern::smpLightning)
                            warn(L("The Lightning base pattern is not supported by this support type; Rectilinear will be used instead."), "support_base_pattern");

                        float extrusion_width = std::min(
                            support_material_flow(object).width(),
                            support_material_interface_flow(object).width());
                        if (object->config().tree_support_tip_diameter < extrusion_width - EPSILON)
                            return { L("Organic support tree tip diameter must not be smaller than support material extrusion width."), object, "tree_support_tip_diameter" };
                        if (object->config().tree_support_branch_diameter_organic < 2. * extrusion_width - EPSILON)
                            return { L("Organic support branch diameter must not be smaller than 2x support material extrusion width."), object, "tree_support_branch_diameter_organic" };
                        if (object->config().tree_support_branch_diameter_organic < object->config().tree_support_tip_diameter)
                            return { L("Organic support branch diameter must not be smaller than support tree tip diameter."), object, "tree_support_branch_diameter_organic" };
                    }
                } else if (object->config().support_base_pattern == SupportMaterialPattern::smpLightning) {
                    // Orca: check if the Lightning base pattern selected
                    warn(L("The Lightning base pattern is not supported by this support type; Rectilinear will be used instead."), "support_base_pattern");
                } else if (object->config().support_base_pattern == SupportMaterialPattern::smpNone) {
                    // Orca: check if the Hollow base pattern selected
                    warn(L("The Hollow base pattern is not supported by this support type; Rectilinear will be used instead."), "support_base_pattern");
                }
            }

            // Do we have custom support data that would not be used?
            // Notify the user in that case.
            if (! object->has_support()) {
                for (const ModelVolume* mv : object->model_object()->volumes) {
                    bool has_enforcers = mv->is_support_enforcer() ||
                        (mv->is_model_part() && mv->supported_facets.has_facets(*mv, EnforcerBlockerType::ENFORCER));
                    if (has_enforcers) {
                        warn(L("Support enforcers are used but support is not enabled. Please enable support."), "", object);
                        break;
                    }
                }
            }

            // Mixed nozzle sizes (Phase 1a): the layer-height ceiling comes from the nozzles THIS
            // object actually uses, not from the smallest nozzle anywhere on the printer. An object
            // that never touches the 0.2 mm head must not be clamped to 0.2 mm because some other
            // object (or an idle extruder) has one.
            std::vector<unsigned int> object_filaments = object->object_extruders();   // 0-based filament ids
            if (object->has_support_material()) {
                const int sup  = object->config().support_filament.value;
                const int supi = object->config().support_interface_filament.value;
                if (sup > 0)
                    object_filaments.emplace_back(unsigned(sup - 1));
                if (supi > 0)
                    object_filaments.emplace_back(unsigned(supi - 1));
                if (sup == 0 || supi == 0)
                    // "use whatever filament is current": any filament of the print may print it.
                    append(object_filaments, extruders);
            } else if (object->has_support_addons()) {
                // Side stabilizers or support fins without supports print with the support filament only.
                const int sup = object->config().support_filament.value;
                if (sup > 0)
                    object_filaments.emplace_back(unsigned(sup - 1));
                else
                    append(object_filaments, extruders);
            }
            if (this->has_wipe_tower())
                // The prime tower shares this object's layer grid and every filament purges into it.
                append(object_filaments, extruders);
            sort_remove_duplicates(object_filaments);
            if (object_filaments.empty())
                object_filaments = extruders;

            double object_min_nozzle_diameter = std::numeric_limits<double>::max();
            double object_max_nozzle_diameter = 0.;
            unsigned int object_min_filament  = object_filaments.empty() ? 0 : object_filaments.front(); // 0-based
            for (unsigned int filament_id : object_filaments) {
                const double d = nozzle_dmr_of_filament0(filament_id);
                object_max_nozzle_diameter = std::max(object_max_nozzle_diameter, d);
                if (d < object_min_nozzle_diameter) {
                    object_min_nozzle_diameter = d;
                    object_min_filament        = filament_id;
                }
            }

            double initial_layer_print_height = m_config.initial_layer_print_height.value;
            double first_layer_min_nozzle_diameter;
            unsigned int first_layer_min_filament = object_min_filament;
            if (object->has_raft()) {
                // if we have raft layers, only support material extruder is used on first layer
                int first_layer_filament = object->config().raft_layers == 1
                    ? object->config().support_interface_filament.value
                    : object->config().support_filament.value;
                first_layer_min_nozzle_diameter = (first_layer_filament <= 0) ?
                    object_min_nozzle_diameter :
                    nozzle_dmr_of_filament0(unsigned(first_layer_filament - 1));
                if (first_layer_filament > 0)
                    first_layer_min_filament = unsigned(first_layer_filament - 1);
            } else {
                // if we don't have raft layers, any nozzle diameter of this object is potentially used in first layer
                first_layer_min_nozzle_diameter = object_min_nozzle_diameter;
                // Mixed nozzle sizes: apply() raised the first layer because only the bigger nozzles print on the bed.
                if (m_mixed_bed_first_layer.raised() && m_mixed_bed_first_layer.nozzle_diameter > first_layer_min_nozzle_diameter) {
                    first_layer_min_nozzle_diameter = m_mixed_bed_first_layer.nozzle_diameter;
                    first_layer_min_filament        = m_mixed_bed_first_layer.filament_id - 1;
                }
            }
            // Per-nozzle process P8 (owner design E): the message names the tool, its size and the setting.
            if (initial_layer_print_height > first_layer_min_nozzle_diameter)
                return {nozzle_layer_height_error(m_config, first_layer_min_filament + 1, true, initial_layer_print_height,
                                                  first_layer_min_nozzle_diameter), object, "initial_layer_print_height"};

            // validate layer_height
            double layer_height = object->config().layer_height.value;
            if (layer_height > object_min_nozzle_diameter)
                return {nozzle_layer_height_error(m_config, object_min_filament + 1, false, layer_height, object_min_nozzle_diameter), object,
                        "layer_height"};

            // Validate extrusion widths, each against the nozzle that prints it.
            std::string err_msg;
            if (!validate_extrusion_width(object->config().get_abs_value("line_width", object_min_nozzle_diameter),
                                          object_min_nozzle_diameter, layer_height, err_msg))
                return {err_msg, object, "line_width"};
            if (object->has_support() || object->has_raft() || object->has_support_addons()) {
                const int sup  = object->config().support_filament.value;
                // Side stabilizers alone print with the support filament only, so the interface
                // filament does not enter into the width check then.
                const int supi = object->has_support_material() ? object->config().support_interface_filament.value : sup;
                // The support line width has to fit the finer of the two support nozzles; filament 0
                // ("current filament") could be any of the object's, so fall back to its minimum.
                double support_nozzle_diameter = std::min(nozzle_dmr_of_filament0(unsigned(std::max(sup, 1) - 1)),
                                                          nozzle_dmr_of_filament0(unsigned(std::max(supi, 1) - 1)));
                if (sup == 0 || supi == 0)
                    support_nozzle_diameter = std::min(support_nozzle_diameter, object_min_nozzle_diameter);
                // Owner hand test 2026-12-03 (H2D 0.8 left, 0.2 right, support on "Default"): the messages and the jump key name
                // the 1-based filament on that finest support nozzle, not "filament 0" and the first tool (the 0.8 Left).
                unsigned int support_filament = unsigned(std::max(sup, supi));
                {
                    double finest = std::numeric_limits<double>::max();
                    auto   consider = [&](unsigned int filament_1based) {
                        if (filament_1based == 0)
                            return;
                        const double d = nozzle_dmr_of_filament0(filament_1based - 1);
                        if (d < finest - EPSILON) {
                            finest           = d;
                            support_filament = filament_1based;
                        }
                    };
                    if (sup == 0 || supi == 0)
                        consider(object_min_filament + 1);
                    consider(unsigned(std::max(sup, 1))); // as support_nozzle_diameter reads it: "Default" counts filament 1 too
                    consider(unsigned(std::max(supi, 1)));
                    if (support_filament == 0)
                        support_filament = object_min_filament + 1;
                }
                double support_width = object->config().get_abs_value("support_line_width", support_nozzle_diameter);
                if (support_width == 0.)
                    support_width = object->config().get_abs_value("line_width", support_nozzle_diameter);
                if (!validate_extrusion_width(support_width, support_nozzle_diameter, layer_height, err_msg))
                    return {width_error(err_msg, "support_line_width", support_filament, support_width, support_nozzle_diameter,
                                        layer_height),
                            object, tool_opt_key("support_line_width", support_filament)};
                // Owner report 2026-12-01 (H2D 0.8 + 0.2, Plate on a 0.4 process): support on "Default" (filament 0) is printed by
                // whichever nozzle is active, the finest one included, with the Plate's support width. Say so, instead of naming
                // "filament 0" and the first tool.
                if ((sup == 0 || supi == 0) && support_nozzle_diameter < object_max_nozzle_diameter - EPSILON &&
                    support_width > support_nozzle_diameter * MAX_FEATURE_WIDTH_TO_NOZZLE_RATIO + EPSILON) {
                    char buf_w[32], buf_n[32];
                    snprintf(buf_w, sizeof(buf_w), "%g", std::round(support_width * 1000.) / 1000.);
                    snprintf(buf_n, sizeof(buf_n), "%g", std::round(support_nozzle_diameter * 1000.) / 1000.);
                    // TRN %1% support line width, %2% the finest nozzle, %3% the filament on it (all mm / numbers).
                    return {Slic3r::format(_u8L("Support line width %1% mm is too wide for the %2% mm nozzle of filament %3%. Support and support "
                                                "interface on \"Default\" print with whichever nozzle is active, this one included. Choose the "
                                                "filaments under Support filament (Support/raft base, Support/raft interface), or use a process for the %2% mm nozzle on Plate."),
                                           buf_w, buf_n, support_filament),
                            object, "support_filament"};
                }
                if (!validate_feature_width_vs_nozzle("support_line_width", support_filament, support_width,
                                                      support_nozzle_diameter, err_msg))
                    return {err_msg, object, tool_opt_key("support_line_width", support_filament)};
                // Owner decision 2026-12-03: support filament matching picks the support filament per wall from the model's
                // filaments. One whose nozzle cannot print the support layer height is named in a warning; it is not swapped
                // for another filament.
                if (object->config().support_filament_matching.value && object->has_support_material() &&
                    this->uses_multiple_nozzle_diameters()) {
                    std::vector<unsigned int> used_filaments;
                    this->used_printing_filaments(used_filaments);
                    for (unsigned int filament : object->object_extruders()) {
                        const AdaptiveLayerHeightRange range = adaptive_layer_height_range_for_nozzle(m_config, filament + 1, used_filaments);
                        if (range.max_height <= EPSILON || range.contains(layer_height))
                            continue;
                        // TRN %1% filament number, %2% its nozzle size, %3% support layer height, %4%-%5% that nozzle's layer height range (mm).
                        warn(Slic3r::format(_u8L("Support filament matching can pick filament %1% for the support, but its %2% mm nozzle cannot "
                                                 "print the %3% mm support layers (its range is %4%-%5% mm). That support may print badly. "
                                                 "Pick the support filaments under Support filament, or use a layer height this nozzle can print."),
                                            filament + 1, float_to_string_decimal_point(nozzle_diameter_for_filament(m_config, filament + 1)),
                                            float_to_string_decimal_point(layer_height), float_to_string_decimal_point(range.min_height),
                                            float_to_string_decimal_point(range.max_height)),
                             "support_filament_matching", object);
                    }
                }
            }
            // Each width option is bounded against the nozzle of the filament its own FlowRole is
            // routed to (PrintRegion::extruder), the same mapping PrintRegion::flow() uses to size
            // the extrusion. skin/skeleton infill ride along with sparse infill.
            static const std::pair<const char *, FlowRole> s_width_roles[] = {
                { "inner_wall_line_width",            frPerimeter },
                { "outer_wall_line_width",            frExternalPerimeter },
                { "sparse_infill_line_width",         frInfill },
                { "internal_solid_infill_line_width", frSolidInfill },
                { "top_surface_line_width",           frTopSolidInfill },
                { "skin_infill_line_width",           frInfill },
                { "skeleton_infill_line_width",       frInfill },
            };
            for (const auto &width_role : s_width_roles)
                for (const PrintRegion &region : object->all_regions()) {
                    // The skin and skeleton widths size only Locked Zag's two bands (Fill.cpp reads them
                    // for a sparse_infill_pattern of lockedzag and for nothing else). Their default is
                    // 100% of the nozzle, which equals the layer height of every 0.2 nozzle / 0.20 mm
                    // preset, so checking them on regions that never print them refused those presets
                    // with "Too small line width" over a setting that has no effect on their G-code.
                    const bool locked_zag_band = std::strcmp(width_role.first, "skin_infill_line_width") == 0 ||
                                                 std::strcmp(width_role.first, "skeleton_infill_line_width") == 0;
                    if (locked_zag_band && region.config().sparse_infill_pattern.value != ipLockedZag)
                        continue;
                    const unsigned int filament_id     = region.extruder(width_role.second);
                    const double       nozzle_diameter = nozzle_dmr_of_filament0(unsigned(std::max<int>(int(filament_id), 1) - 1));
                    // A role width left at 0 falls back to the object's line_width, exactly as
                    // PrintRegion::flow() does, so validate the width that will really be used.
                    double width = region.config().get_abs_value(width_role.first, nozzle_diameter);
                    if (width == 0.)
                        width = object->config().get_abs_value("line_width", nozzle_diameter);
                    if (!validate_extrusion_width(width, nozzle_diameter, layer_height, err_msg))
                        return {width_error(err_msg, width_role.first, filament_id, width, nozzle_diameter, layer_height), object,
                                tool_opt_key(width_role.first, filament_id)};
                    if (!validate_feature_width_vs_nozzle(width_role.first, filament_id, width, nozzle_diameter, err_msg))
                        return {err_msg, object, tool_opt_key(width_role.first, filament_id)};
                }

            // EdgeSlicer surface filaments: a bottom skin on another filament than the solid infill prints the
            // internal solid infill width on that filament's nozzle (LayerRegion::flow()), so check it there too.
            for (const PrintRegion &region : object->all_regions()) {
                const PrintRegionConfig &rc     = region.config();
                const int                bottom = bottom_surface_filament_1based(rc);
                if (rc.bottom_shell_layers.value <= 0 || bottom <= 0 || bottom == int(region.extruder(frSolidInfill)))
                    continue;
                const char  *key             = "internal_solid_infill_line_width";
                const double nozzle_diameter = nozzle_dmr_of_filament0(unsigned(bottom - 1));
                double       width = bottom_surface_role_width(rc, rc.internal_solid_infill_line_width, rc.nozzle_internal_solid_infill_line_width)
                                   .get_abs_value(nozzle_diameter);
                if (width == 0.)
                    width = object->config().get_abs_value("line_width", nozzle_diameter);
                if (!validate_extrusion_width(width, nozzle_diameter, layer_height, err_msg))
                    return {width_error(err_msg, key, unsigned(bottom), width, nozzle_diameter, layer_height), object,
                            tool_opt_key(key, unsigned(bottom))};
                if (!validate_feature_width_vs_nozzle(key, unsigned(bottom), width, nozzle_diameter, err_msg))
                    return {err_msg, object, tool_opt_key(key, unsigned(bottom))};
            }

            // ORCA: Bridge line width. It sizes the bridges and overhang walls of every role that
            // uses bridging_flow(), each against the nozzle of its own filament. 0 (the default)
            // keeps the usual widths and is always valid.
            const bool allow_thin_bridge_width = object->config().thick_bridges && object->config().thick_internal_bridges;
            for (const PrintRegion &region : object->all_regions()) {
                const auto &bridge_width_opt = region.config().bridge_line_width;
                for (FlowRole bridge_role : { frPerimeter, frInfill, frSolidInfill, frTopSolidInfill }) {
                    const double nozzle_diameter = nozzle_dmr_of_filament0(unsigned(std::max<int>(int(region.extruder(bridge_role)), 1) - 1));
                    const double bridge_width    = bridge_width_opt.get_abs_value(nozzle_diameter);
                    if (bridge_width <= 0.)
                        continue;
                    if (bridge_width > nozzle_diameter) {
                        err_msg = L("Bridge line width must not exceed nozzle diameter");
                        return { err_msg, object, "bridge_line_width" };
                    }
                    // A bridge as wide as the layer is tall is a round strand, the same as a thick bridge.
                    if (!allow_thin_bridge_width && bridge_width < layer_height) {
                        err_msg = L("Too small line width");
                        return { err_msg, object, "bridge_line_width" };
                    }
                }
            }
        }
    }

    // Orca: G92 E0 is not supported when using absolute extruder addressing
    // This check is modified from PrusaSlicer, the original author is Vojtech Bubnik
    // Orca (#13933): a lower-case "g92 e0" satisfies the case-insensitive pattern below but is not understood by the
    // firmware / G-code processor, so in relative mode only the exact upper-case form counts as a reset.
    // https://github.com/OrcaSlicer/OrcaSlicer/issues/13927

    // Matches "G92 E0" in any letter case, with various forms of writing the zero and an optional comment.
    static const boost::regex regex_g92e0 {
        "^[ \\t]*[gG]92[ \\t]*[eE](0(\\.0*)?|\\.0+)[ \\t]*(;.*)?$"
    };
    // Matches only the exact upper-case "G92 E0".
    static const boost::regex regex_g92e0_correct {
        "^[ \\t]*G92[ \\t]*E(0(\\.0*)?|\\.0+)[ \\t]*(;.*)?$"
    };

    const bool before_has_g92_any = boost::regex_search(m_config.before_layer_change_gcode.value, regex_g92e0);
    const bool layer_has_g92_any  = boost::regex_search(m_config.layer_change_gcode.value, regex_g92e0);

    if (m_config.use_relative_e_distances) {
        // Relative mode: "G92 E0" is required to reset the extruder position.
        const bool before_has_g92_exact = boost::regex_search(m_config.before_layer_change_gcode.value, regex_g92e0_correct);
        const bool layer_has_g92_exact  = boost::regex_search(m_config.layer_change_gcode.value, regex_g92e0_correct);

        // Wrong case found?
        if (before_has_g92_any && !before_has_g92_exact)
            return {L("\"G92 E0\" was found in before_layer_change_gcode, but the G or E are not uppercase. "
                      "Please change them to the exact uppercase \"G92 E0\"."),
                    nullptr, "before_layer_change_gcode"};
        if (layer_has_g92_any && !layer_has_g92_exact)
            return {L("\"G92 E0\" was found in layer_change_gcode, but the G or E are not uppercase. "
                      "Please change them to the exact uppercase \"G92 E0\"."),
                    nullptr, "layer_change_gcode"};

        // Only Marlin flavours need the reset; BBL printers do not.
        // See GH issues #6336 #5073
        if ((m_config.gcode_flavor == gcfMarlinLegacy || m_config.gcode_flavor == gcfMarlinFirmware) && !is_BBL_printer() &&
            !before_has_g92_exact && !layer_has_g92_exact)
            return {L("Relative extruder addressing requires resetting the extruder position at each layer to "
                      "prevent loss of floating point accuracy. Add \"G92 E0\" to layer_gcode."),
                    nullptr, "before_layer_change_gcode"};
    } else {
        // Absolute mode: any occurrence of "G92 E0" is incompatible.
        if (before_has_g92_any)
            return {L("\"G92 E0\" was found in before_layer_change_gcode, which is incompatible with absolute extruder "
                      "addressing."),
                    nullptr, "before_layer_change_gcode"};
        if (layer_has_g92_any)
            return {L("\"G92 E0\" was found in layer_change_gcode, which is incompatible with absolute extruder "
                      "addressing."),
                    nullptr, "layer_change_gcode"};
    }

    const ConfigOptionDef* bed_type_def = print_config_def.get("curr_bed_type");
    assert(bed_type_def != nullptr);

	    // ORCA: a bed temperature of 0 marks the plate type as unsupported, but other printers also use it for an
	    // unheated bed (Orca #18109): refused on Bambu Lab printers only, a warning elsewhere.
	    if (is_BBL_printer() || m_config.support_multi_bed_types.value) {
	    const t_config_enum_values* bed_type_keys_map = bed_type_def->enum_keys_map;
	    const ConfigOptionInts* bed_temp_opt = m_config.option<ConfigOptionInts>(get_bed_temp_key(m_config.curr_bed_type));
	    for (unsigned int extruder_id : extruders) {
	        int curr_bed_temp = bed_temp_opt->get_at(extruder_id);
	        if (curr_bed_temp == 0 && bed_type_keys_map != nullptr) {
	            std::string bed_type_name;
	            for (auto item : *bed_type_keys_map) {
	                if (item.second == m_config.curr_bed_type) {
	                    bed_type_name = item.first;
	                    break;
	                }
	            }

	            StringObjectException except;
	            except.string = Slic3r::format(L("Plate %d: %s does not support filament %s"), this->get_plate_index() + 1, L(bed_type_name), extruder_id + 1);
	            except.string += "\n";
	            except.type   = STRING_EXCEPT_FILAMENT_NOT_MATCH_BED_TYPE;
	            except.params.push_back(std::to_string(this->get_plate_index() + 1));
	            except.params.push_back(L(bed_type_name));
	            except.params.push_back(std::to_string(extruder_id+1));
	            except.object = nullptr;
	            if (is_BBL_printer())
	                return except;
	            add_warning(std::move(except));
	        }
	    }
    }

    // check if print speed/accel/jerk is higher than the maximum speed of the printer
    if (warnings) {
        // The motion-ability checks are mutually exclusive (gated on warning_key), so collect the
        // single one that fires into a local and push it once - separate from the precise-wall,
        // adaptive-PA and shrinkage warnings, which stack independently.
        StringObjectException motion_warning;
        try {
            auto check_motion_ability_object_setting = [&](const std::vector<std::string>& keys_to_check, double limit) -> std::string {
                std::string warning_key;
                for (const auto& key : keys_to_check) {
                    if (m_default_object_config.get_abs_value(key) > limit) {
                        warning_key = key;
                        break;
                    }
                }
                return warning_key;
            };
            auto check_motion_ability_region_setting = [&](const std::vector<std::string>& keys_to_check, double limit) -> std::string {
                std::string warning_key;
                for (const auto& key : keys_to_check) {
                    if (m_default_region_config.get_abs_value(key) > limit) {
                        warning_key = key;
                        break;
                    }
                }
                return warning_key;
            };
            std::string warning_key;

            const auto max_junction_deviation = m_config.machine_max_junction_deviation.values[0];
            const bool ignore_jerk_validation = m_config.gcode_flavor == gcfMarlinFirmware && max_junction_deviation > 0;

            // check jerk
            if (!ignore_jerk_validation) {
                if (m_default_object_config.default_jerk.values.front() == 1 || m_default_object_config.outer_wall_jerk.values.front() == 1 ||
                    m_default_object_config.inner_wall_jerk.values.front() == 1) {
                   motion_warning.string = L("Setting the jerk speed too low could lead to artifacts on curved surfaces");
                   if (m_default_object_config.outer_wall_jerk.values.front() == 1)
                        warning_key = "outer_wall_jerk";
                   else if (m_default_object_config.inner_wall_jerk.values.front() == 1)
                        warning_key = "inner_wall_jerk";
                   else
                        warning_key = "default_jerk";

                   motion_warning.opt_key = warning_key;
                }

                if (warning_key.empty() && m_default_object_config.default_jerk.values.front() > 0) {
                   std::vector<std::string> jerk_to_check = {"default_jerk",     "outer_wall_jerk",    "inner_wall_jerk", "infill_jerk",
                                                             "top_surface_jerk", "initial_layer_jerk", "travel_jerk"};
                   const auto               max_jerk = std::min(m_config.machine_max_jerk_x.values[0], m_config.machine_max_jerk_y.values[0]);
                   warning_key.clear();
                   if (m_default_object_config.default_jerk.values.front() > 0)
                        warning_key = check_motion_ability_object_setting(jerk_to_check, max_jerk);
                   if (!warning_key.empty()) {
                        motion_warning.string = L(
                            "The jerk setting exceeds the printer's maximum jerk (machine_max_jerk_x/machine_max_jerk_y).\n"
                            "Orca will automatically cap the jerk speed to ensure it doesn't surpass the printer's capabilities.\n"
                            "You can adjust the maximum jerk setting in your printer's configuration to get higher speeds.");
                        motion_warning.opt_key = warning_key;
                   }
                }
            }
            // check junction deviation
            else if (m_default_object_config.default_junction_deviation.values.front() > max_junction_deviation) {
                motion_warning.string  = L( "Junction deviation setting exceeds the printer's maximum value (machine_max_junction_deviation).\n"
                                      "Orca will automatically cap the junction deviation to ensure it doesn't surpass the printer's capabilities.\n"
                                      "You can adjust the machine_max_junction_deviation value in your printer's configuration to get higher limits.");
                motion_warning.opt_key = "default_junction_deviation";
            }
            
            // check acceleration
            const auto max_accel = m_config.machine_max_acceleration_extruding.values[0];
            if (warning_key.empty() && m_default_object_config.default_acceleration.values.front() > 0 && max_accel > 0) {
               const bool support_travel_acc = (m_config.gcode_flavor == gcfRepetier || m_config.gcode_flavor == gcfMarlinFirmware ||
                                                m_config.gcode_flavor == gcfRepRapFirmware);

               std::vector<std::string> accel_to_check;
               if (!support_travel_acc)
                    accel_to_check = {
                        "default_acceleration",
                        "inner_wall_acceleration",
                        "outer_wall_acceleration",
                        "bridge_acceleration",
                        "initial_layer_acceleration",
                        "first_layer_travel_acceleration",
                        "sparse_infill_acceleration",
                        "internal_solid_infill_acceleration",
                        "top_surface_acceleration",
                        "travel_acceleration",
                    };
               else
                    accel_to_check = {
                        "default_acceleration",
                        "inner_wall_acceleration",
                        "outer_wall_acceleration",
                        "bridge_acceleration",
                        "initial_layer_acceleration",
                        "sparse_infill_acceleration",
                        "internal_solid_infill_acceleration",
                        "top_surface_acceleration",
                    };
               warning_key = check_motion_ability_object_setting(accel_to_check, max_accel);
               if (!warning_key.empty()) {
                    motion_warning.string  = L("The acceleration setting exceeds the printer's maximum acceleration "
                                          "(machine_max_acceleration_extruding).\nOrca will "
                                          "automatically cap the acceleration speed to ensure it doesn't surpass the printer's "
                                          "capabilities.\nYou can adjust the "
                                          "machine_max_acceleration_extruding value in your printer's configuration to get higher speeds.");
                    motion_warning.opt_key = warning_key;
               }
               if (support_travel_acc) {
                    const auto max_travel = m_config.machine_max_acceleration_travel.values[0];
                    if (max_travel > 0) {
                        accel_to_check = {
                            "travel_acceleration",
                            "first_layer_travel_acceleration",
                        };
                        warning_key = check_motion_ability_object_setting(accel_to_check, max_travel);
                        if (!warning_key.empty()) {
                            motion_warning.string = L(
                                "The travel acceleration setting exceeds the printer's maximum travel acceleration "
                                "(machine_max_acceleration_travel).\nOrca will "
                                "automatically cap the travel acceleration speed to ensure it doesn't surpass the printer's "
                                "capabilities.\nYou can adjust the "
                                "machine_max_acceleration_travel value in your printer's configuration to get higher speeds.");
                            motion_warning.opt_key = warning_key;
                        }
                    }
               }
            }

            // check speed
            // Orca: disable the speed check for now as we don't cap the speed
            // if (warning_key.empty()) {
            //    auto       speed_to_check = {"inner_wall_speed",  "outer_wall_speed", "sparse_infill_speed",   "internal_solid_infill_speed",
            //                                 "top_surface_speed", "bridge_speed",     "internal_bridge_speed", "gap_infill_speed"};
            //    const auto max_speed      = std::min(m_config.machine_max_speed_x.values[0], m_config.machine_max_speed_y.values[0]);
            //    warning_key.clear();
            //    warning_key = check_motion_ability_region_setting(speed_to_check, max_speed);
            //    if (warning_key.empty() && m_config.travel_speed.values.front() > max_speed)
            //         warning_key = "travel_speed";
            //    if (!warning_key.empty()) {
            //         motion_warning.string = L(
            //             "The speed setting exceeds the printer's maximum speed (machine_max_speed_x/machine_max_speed_y).\nOrca will "
            //             "automatically cap the print speed to ensure it doesn't surpass the printer's capabilities.\nYou can adjust the "
            //             "maximum speed setting in your printer's configuration to get higher speeds.");
            //         motion_warning.opt_key = warning_key;
            //    }
            // }

            // check wall sequence and precise outer wall
            if (m_default_region_config.precise_outer_wall && m_default_region_config.wall_sequence != WallSequence::InnerOuter)
                warn(L("The precise wall option will be ignored for outer-inner or inner-outer-inner wall sequences."), "precise_outer_wall");

            // Orca #14198: check the adaptive pressure advance model of every filament that uses it.
            // Edge: enable_pressure_advance is flow-variant (read as the G-code generator does).
            {
                for (unsigned int extruder_id : extruders) {
                    if (!m_config.adaptive_pressure_advance.get_at(extruder_id) ||
                        !get_value_at(m_config, m_config.enable_pressure_advance, ConfigFlowDomain::Filament, extruder_id))
                        continue;
                    const std::string &pa_model = m_config.adaptive_pressure_advance_model.get_at(extruder_id);
                    const std::string  pa_error = AdaptivePAProcessor::validate_adaptive_pa_model(pa_model);
                    if (!pa_error.empty()) {
                        // TRN %1% is the filament number as shown in the filament list, starting from 1.
                        // one warning per filament, the notifications stack
                        std::string msg = Slic3r::format(L("Adaptive pressure advance of filament %1% is not set up, so its normal pressure advance is used."),
                                                         extruder_id + 1);
                        // Name the invalid line, unless the measurements are still the default zeros.
                        if (pa_model.find_first_not_of("0., \t\r\n") != std::string::npos)
                            msg += "\n" + pa_error;
                        warn(msg, "adaptive_pressure_advance_model");
                    }
                }
            }

        } catch (std::exception& e) {
            BOOST_LOG_TRIVIAL(warning) << "Orca: validate motion ability failed: " << e.what() << std::endl;
        }
        if (!motion_warning.string.empty())
            add_warning(motion_warning);
    }
    for (const PrintObject *object : m_objects)
        for (size_t region_id = 0; region_id < object->num_printing_regions(); ++ region_id) {
            const PrintRegionConfig &config = object->printing_region(region_id).config();
            if (config.counterbore_hole_bridging == chbBridges && (config.bridge_pattern == ipContourConcentric || config.bridge_pattern == ipSpiralInset)) {
                warn(L("Partially bridged counterbore holes do not print well with the Contour Concentric and Spiral Inset external bridge patterns in most cases: "
                       "the loops run along the open side of each strip and leave small gaps. Auto, Rectilinear or One-way Rectilinear suit them better."),
                     "bridge_pattern", object);
                break;
            }
        }
    if (!this->has_same_shrinkage_compensations())
        warn(L("Filament shrinkage will not be used because filament shrinkage for the used filaments differs significantly."));
    if (std::string off_bed = this->prime_tower_off_bed_error(); !off_bed.empty())
        return {off_bed};
    return {};
}

#if 0
// the bounding box of objects placed in copies position
// (without taking skirt/brim/support material into account)
BoundingBox Print::bounding_box() const
{
    BoundingBox bb;
    for (const PrintObject *object : m_objects)
        for (const PrintInstance &instance : object->instances()) {
        	BoundingBox bb2(object->bounding_box());
        	bb.merge(bb2.min + instance.shift);
        	bb.merge(bb2.max + instance.shift);
        }
    return bb;
}

// the total bounding box of extrusions, including skirt/brim/support material
// this methods needs to be called even when no steps were processed, so it should
// only use configuration values
BoundingBox Print::total_bounding_box() const
{
    // get objects bounding box
    BoundingBox bb = this->bounding_box();

    // we need to offset the objects bounding box by at least half the perimeters extrusion width
    Flow perimeter_flow = m_objects.front()->get_layer(0)->get_region(0)->flow(frPerimeter);
    double extra = perimeter_flow.width/2;

    // consider support material (and side stabilizers, which print as support)
    if (this->uses_support_filament()) {
        extra = std::max(extra, SUPPORT_MATERIAL_MARGIN);
    }

    // consider brim and skirt
    if (m_config.brim_width.value > 0) {
        Flow brim_flow = this->brim_flow();
        extra = std::max(extra, m_config.brim_width.value + brim_flow.width/2);
    }
    if (this->has_skirt()) {
        int skirts = m_config.skirt_loops.value;
        if (skirts == 0 && this->has_infinite_skirt()) skirts = 1;
        Flow skirt_flow = this->skirt_flow();
        extra = std::max(
            extra,
            m_config.brim_width.value
                + m_config.skirt_distance.value
                + skirts * skirt_flow.spacing()
                + skirt_flow.width/2
        );
    }

    if (extra > 0)
        bb.offset(scale_(extra));

    return bb;
}
#endif

double Print::skirt_first_layer_height() const
{
    return m_config.initial_layer_print_height.value;
}

// Mixed first slab (review S2, owner D2): on a plate with a bed slab the brim and skirt go down with the first layer's
// filaments, never with a slab's (GCode::process_layer()), so they are sized for a filament that prints on layer 0 and
// is not a slab's: the first such wall filament (1-based). 0 on a plate without a bed slab, or when every bed contact is
// a slab, which keeps the sizing as it was.
static unsigned int bed_slab_plate_first_layer_filament(const PrintObjectPtrs &objects)
{
    auto is_slab = [](const LayerRegion *layerm) {
        return std::any_of(layerm->adaptive_merge_patches.begin(), layerm->adaptive_merge_patches.end(),
                           [](const AdaptiveMergePatch &patch) { return patch.bottom_idx == 0; });
    };
    bool         slab     = false;
    unsigned int filament = 0;
    for (const PrintObject *object : objects) {
        if (! object->bed_slab_allowed() || object->layers().empty())
            continue;
        for (const LayerRegion *layerm : object->layers().front()->regions()) {
            if (layerm->slices.empty())
                continue;
            if (is_slab(layerm))
                slab = true;
            else if (filament == 0)
                filament = layerm->extruder(frExternalPerimeter);
        }
        for (const SupportLayer *layer : object->support_layers())
            if (layer->id() > 0 && layer->base_slab_height > EPSILON && layer->print_z - layer->base_slab_height <= EPSILON)
                slab = true;
    }
    return slab ? filament : 0;
}

Flow Print::brim_flow() const
{
    // Orca #17655: the first object's chosen brim filament, otherwise the first region's wall filament.
    const int          chosen_brim_filament = m_objects.empty() ? 0 : m_objects.front()->config().brim_filament_id.value;
    const unsigned int slab_plate_filament  = chosen_brim_filament > 0 ? 0u : bed_slab_plate_first_layer_filament(m_objects);
    const unsigned int brim_filament        = chosen_brim_filament > 0 ? unsigned(chosen_brim_filament) :
                                              slab_plate_filament > 0  ? slab_plate_filament :
                                                                         unsigned(m_print_regions.front()->config().wall_filament.value);
    // Per-nozzle process P6: the first-layer width of the brim filament's nozzle (P5 deferred item).
    ConfigOptionFloatOrPercent width = initial_layer_line_width_for_filament(m_config, brim_filament);
    if (width.value <= 0)
        width = m_print_regions.front()->config().inner_wall_line_width;
    if (width.value <= 0)
        width = m_objects.front()->config().line_width;

    /* We currently use a random region's perimeter extruder.
       While this works for most cases, we should probably consider all of the perimeter
       extruders and take the one with, say, the smallest index.
       The same logic should be applied to the code that selects the extruder during G-code
       generation as well. */
    return Flow::new_from_config_width(
        frPerimeter,
        // Flow::new_from_config_width takes care of the percent to value substitution
		width,
        (float)nozzle_diameter_for_filament(m_config, brim_filament),
		(float)this->skirt_first_layer_height());
}

bool PrintObject::lies_on_bed_slabs() const
{
    if (! this->bed_slab_allowed() || m_layers.empty())
        return false;
    const LayerRegionPtrs &regions = m_layers.front()->regions();
    auto has_slab = [](const LayerRegion *layerm) {
        return std::any_of(layerm->adaptive_merge_patches.begin(), layerm->adaptive_merge_patches.end(),
                           [](const AdaptiveMergePatch &patch) { return patch.bottom_idx == 0 && patch.top_idx > 0 && ! patch.area().empty(); });
    };
    // What a region with a slab prints on the first layer itself is only the low end of a wedge.
    return std::any_of(regions.begin(), regions.end(), has_slab) &&
           std::none_of(regions.begin(), regions.end(), [&has_slab](const LayerRegion *layerm) {
               return layerm->has_extrusions() && ! has_slab(layerm); });
}

const LayerRegion *Print::slab_brim_region(const PrintObject &object, double *slab_height) const
{
    if (m_config.print_sequence != PrintSequence::ByObject || object.config().brim_filament_id.value > 0 || ! object.lies_on_bed_slabs())
        return nullptr;
    // The largest slab on the bed.
    const LayerRegion *out       = nullptr;
    double             best_area = 0.;
    const Layer       &first     = *object.layers().front();
    for (size_t region_id = 0; region_id < first.regions().size(); ++ region_id)
        for (const AdaptiveMergePatch &patch : first.regions()[region_id]->adaptive_merge_patches) {
            if (patch.bottom_idx != 0 || patch.top_idx == 0 || patch.top_idx >= object.layer_count())
                continue;
            const LayerRegion *layerm = object.get_layer(int(patch.top_idx))->regions()[region_id];
            if (const double area = Slic3r::area(patch.area()); area > best_area && layerm->has_extrusions()) {
                best_area = area;
                out       = layerm;
                if (slab_height != nullptr)
                    *slab_height = patch.merged_height;
            }
        }
    return out;
}

Flow Print::brim_flow(const PrintObject &object) const
{
    double             height = 0.;
    const LayerRegion *slab   = this->slab_brim_region(object, &height);
    return slab != nullptr ? slab->flow(frPerimeter, height) : this->brim_flow();
}

Flow Print::skirt_flow() const
{

    // Orca: fall back to m_config if no objects are present
    // Per-nozzle process P6: the first-layer / default width of the skirt filament's nozzle (P5 deferred item).
    // Support "0 = current filament" reads the first extruder's nozzle below, which filament 1 prints on.
    // Mixed first slab (review S2): on a plate with a bed slab, a filament that prints the first layer.
    const unsigned int slab_plate_filament = bed_slab_plate_first_layer_filament(m_objects);
    const unsigned int skirt_filament = slab_plate_filament > 0 ? slab_plate_filament :
                                        m_objects.empty() ? 1u : unsigned(std::max(1, m_objects.front()->config().support_filament.value));
    ConfigOptionFloatOrPercent width = initial_layer_line_width_for_filament(m_config, skirt_filament);
    if (width.value <= 0)
        width = m_objects.empty() ? m_config.initial_layer_line_width : line_width_for_filament(m_config, m_objects.front()->config().line_width, skirt_filament);

    /* We currently use a random object's support material extruder.
       While this works for most cases, we should probably consider all of the support material
       extruders and take the one with, say, the smallest index;
       The same logic should be applied to the code that selects the extruder during G-code
       generation as well. */
    return Flow::new_from_config_width(frPerimeter,
                                       // Flow::new_from_config_width takes care of the percent to value substitution
                                       width,
                                       (float) nozzle_diameter_for_filament(m_config, slab_plate_filament > 0 ? slab_plate_filament :
                                           m_objects.empty() ? 1u : unsigned(m_objects.front()->config().support_filament.value)),
                                       (float) this->skirt_first_layer_height());
}

bool Print::has_support_material() const
{
    for (const PrintObject *object : m_objects)
        if (object->has_support_material())
            return true;
    return false;
}

bool Print::uses_support_filament() const
{
    for (const PrintObject *object : m_objects)
        if (object->uses_support_filament())
            return true;
    return false;
}

// Ultra (H2C 3MF schema): ported verbatim from BambuStudio Print::support_material_on_wipe_tower
// (src/libslic3r/Print.cpp). Reported in slice_info.config so the printer knows the prime tower
// carries a support-only filament.
bool Print::support_material_on_wipe_tower() const
{
    if (!this->has_wipe_tower() || !this->uses_support_filament())
        return false;

    for (const PrintObject *object : m_objects) {
        if (!object->uses_support_filament())
            continue;

        const std::vector<unsigned int> obj_filaments = object->object_extruders();
        const int                       support_fil   = object->config().support_filament;
        // Side stabilizers alone never print the interface filament.
        const int                       support_interface_fil = object->has_support_material() ? object->config().support_interface_filament.value : 0;

        auto support_differs_from_body = [&](int filament_1based) -> bool {
            if (filament_1based <= 0)
                return false;
            const unsigned int filament_0based = static_cast<unsigned int>(filament_1based - 1);
            return std::find(obj_filaments.begin(), obj_filaments.end(), filament_0based) == obj_filaments.end();
        };

        if (support_differs_from_body(support_fil) || support_differs_from_body(support_interface_fil))
            return true;
    }
    return false;
}

/*  This method assigns extruders to the volumes having a material
    but not having extruders set in the volume config. */
void Print::auto_assign_extruders(ModelObject* model_object) const
{
    // only assign extruders if object has more than one volume
    if (model_object->volumes.size() < 2)
        return;

//    size_t extruders = m_config.nozzle_diameter.values.size();
    for (size_t volume_id = 0; volume_id < model_object->volumes.size(); ++ volume_id) {
        ModelVolume *volume = model_object->volumes[volume_id];
        //FIXME Vojtech: This assigns an extruder ID even to a modifier volume, if it has a material assigned.
        if ((volume->is_model_part() || volume->is_modifier()) && ! volume->material_id().empty() && ! volume->config.has("extruder"))
            volume->config.set("extruder", int(volume_id + 1));
    }
}

void  PrintObject::set_shared_object(PrintObject *object)
{
    m_shared_object = object;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, found shared object from %2%")%this%m_shared_object;
}

void  PrintObject::clear_shared_object()
{
    if (m_shared_object) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, clear previous shared object data %2%")%this %m_shared_object;
        m_layers.clear();
        m_support_layers.clear();

        m_shared_object = nullptr;

        invalidate_all_steps_without_cancel();
    }
}

void  PrintObject::copy_layers_from_shared_object()
{
    if (m_shared_object) {
        // Orca: Print::process() calls this once per slice for each sharing object, after clear_shared_object() has
        // emptied any earlier alias, so the vectors hold only layers this object sliced itself before it started sharing
        // (or nothing). Free them here, as clear_support_layers() / clear_layers() would; those skip deletion while
        // m_shared_object is set.
        for (SupportLayer *layer : m_support_layers)
            delete layer;
        for (Layer *layer : m_layers)
            delete layer;
        m_layers.clear();
        m_support_layers.clear();

        firstLayerObjSliceByVolume.clear();
        firstLayerObjSliceByGroups.clear();

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, copied layers from object %2%")%this%m_shared_object;
        m_layers = m_shared_object->layers();
        m_support_layers = m_shared_object->support_layers();

        firstLayerObjSliceByVolume = m_shared_object->firstLayerObjSlice();
        firstLayerObjSliceByGroups = m_shared_object->firstLayerObjGroups();
    }
}

void  PrintObject::copy_layers_overhang_from_shared_object()
{
    if (m_shared_object) {
        for (size_t index = 0; index <  m_layers.size() && index <  m_shared_object->m_layers.size(); index++)
        {
            Layer* layer_src = m_layers[index];
            layer_src->loverhangs = m_shared_object->m_layers[index]->loverhangs;
            layer_src->loverhangs_bbox = m_shared_object->m_layers[index]->loverhangs_bbox;
        }
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, copied layer overhang from object %2%")%this%m_shared_object;
    }
}


// Orca #17885: the first layer's bbox over all instances. Instances share the same slices, but have different
// positions on the plate (before, only instances()[0] was counted). Shared by get_first_layer_bbox() and the Low RAM
// copy remember_first_layer_for_release(), so the two cannot drift apart.
BoundingBox PrintObject::first_layer_instances_bbox(const Layer &layer) const
{
    BoundingBox bbox;
    BoundingBox layer_bbox;
    for (const BoundingBox &bb : layer.lslices_bboxes)
        layer_bbox.merge(bb);
    if (layer_bbox.defined)
        for (const PrintInstance &instance : instances()) {
            BoundingBox bb = layer_bbox;
            bb.translate(instance.shift_without_plate_offset());
            bbox.merge(bb);
        }
    return bbox;
}

// BBS
BoundingBox PrintObject::get_first_layer_bbox(float& a, float& layer_height, std::string& name)
{
    BoundingBox bbox;
    a = 0;
    name = this->model_object()->name;
    if (layer_count() == 0 && m_released_first_layer.valid) {
        // Low RAM mode: the layers were released after the export (Print::release_slice_data()).
        bbox         = m_released_first_layer.bbox;
        a            = m_released_first_layer.area;
        layer_height = m_released_first_layer.layer_height;
    } else if (layer_count() > 0) {
        auto layer = get_layer(0);
        layer_height = layer->height;
        bbox = first_layer_instances_bbox(*layer);
        for (auto slice : layer->lslices) {
            a += area(slice);
        }
    }
    if (has_brim())
        bbox = firstLayerObjectBrimBoundingBox;
    return bbox;
}

// ============================================================================
// CHAMELEON_DEBUG diagnostic logging (v2.5c, support-match pass instrumentation)
// ============================================================================
// Purpose: discriminate why a color's bucket never forms at a given support layer -
// see docs/superpowers/sdd/2026-08-29-support-interface-match/progress.md's v2.5a
// section and the round-4 GUI refutation this instruments for (white claw supports
// painting teal even though the max-2 trim never fires there - so either the k=1
// nearest-wall vote never samples a white wall at that layer, or the min-benefit gate
// kills the (tiny) claw bucket anyway).
//
// GUI slicing runs on a background thread whose BOOST_LOG_TRIVIAL output does not
// reliably land in the GUI's own log sink (Part 1's own hard-won lesson - the file sink
// wired up by set_log_path_and_level, utils.cpp, is not guaranteed to see every
// background-thread message on a GUI slice the way a CLI run does), so this writes
// directly to its own file via fopen-append instead of routing through
// BOOST_LOG_TRIVIAL - boost::nowide::fopen, the same idiom GCode.cpp/GCodeReader.cpp/
// GCodeProcessor.cpp already use elsewhere in this codebase for exactly this "open,
// write, close" pattern (never held open across calls, so a crash mid-slice never loses
// buffered-but-unflushed lines).
//
// Gate: chameleon_debug_enabled() reads getenv("CHAMELEON_DEBUG") exactly ONCE
// (function-local static). chameleon_assign_support_interfaces reads this ONCE per
// pass invocation into a local bool and threads that bool through every call site
// below it - nothing past that one getenv call runs when the env var is unset (every
// logging/formatting call below is behind `if (chameleon_debug_on)`; WallSampleIndex::
// add_polyline's own sample_count_out and apply_bucket_caps' own debug_out stay
// nullptr, so their own instrumentation is a no-op pointer compare too - see each
// function's own header comment).
//
// Log destination: <data_dir()>/log/chamdbg_support.log (data_dir() resolves to
// %APPDATA%\Snapmaker_Orca on Windows - see utils.cpp's set_log_path_and_level for the
// same log/ subfolder convention this mirrors). Appended to, never truncated - a fresh
// run's lines simply accumulate after any earlier run's; plain text, one record per
// line, never rotated or size-capped (diagnostic tool, not a production log stream).
//
// Line format - every value is a single token with no embedded whitespace, so a line
// splits cleanly into `key=value` fields on whitespace:
//   obj=<ordinal> print_z=<mm> height=<mm> fallback=<extruder> base_fallback=<extruder>
//   free_windowed=<id,id,...> free_strict=<id,id,...> base_cast_mm=<mm>
//   contact_layers=<li,li,...> coplanar_layers=<li,li,...>
//   band_samples=<li:e<id>=<count>,e<id>=<count>;li:...>
//   coplanar_samples=<li:e<id>=<count>,e<id>=<count>;li:...>
//   proj_hits=<n> proj_misses=<n> proj_hits_base=<n> proj_misses_base=<n>
//   buckets=<e<id>:before=<mm>,after=<mm>,outcome=<kept|kept_exempt|gated|trimmed>,redirect=<id|none>;...>
// v2.5d: band_samples/coplanar_samples replace the old single wall_samples= field -
// band_samples is the union (contact-band + coplanar) index interface/ironing vote
// against, unchanged in content/meaning from the old field; coplanar_samples is the
// NEW coplanar-only index base votes against (root cause fix below) - see
// chameleon_assign_support_interfaces' band_idx/coplanar_wall_idx declaration comment
// for why base needed its own, narrower electorate.
// v2.5e: proj_hits/proj_misses count every projection lookup this layer
// (chameleon_assign_support_interfaces' projection_lookup local, threaded through
// BrimFilament.hpp's chameleon_build_support_resolvers) - hit = the model surface
// directly above the sample resolved it (projection-first won); miss = the sample fell
// through to its role's own nearest-wall vote instead. Originally an interface/ironing-
// only signal (base had no projection branch yet). v2.5e review M3 flagged that even
// then, interface and ironing lookups landed in this ONE shared pair with no way to
// tell which role contributed which count (both roles call the identical resolver, see
// ChameleonSupportResolvers::ironing_resolver's own comment) - noted as cosmetic/
// documentation-level, not fixed at the time.
// v2.5f: base now ALSO tries projection first (chameleon_build_support_resolvers,
// BrimFilament.hpp/.cpp - see that function's decision-rule comment), through the SAME
// shared projection_lookup, so proj_hits/proj_misses now count ALL THREE roles combined
// - widening, not just carrying forward, the v2.5e review M3 note above. Fixed the
// base-vs-(interface+ironing) half of that conflation while extending the field (the
// discriminator this task actually needs - "is base's new projection branch engaging"):
// proj_hits_base/proj_misses_base (new fields, this line) isolate base's own share via
// a before/after snapshot of the same shared counters taken around base's own
// partition_support_entities call (chameleon_assign_support_interfaces' own per-layer
// loop is a plain sequential `for`, not a tbb::parallel_for, so the snapshot cannot
// race - see that loop's own comment at the snapshot site). proj_hits/proj_misses minus
// proj_hits_base/proj_misses_base is therefore interface+ironing's own combined share -
// the M3 conflation between THOSE two specifically is left as-is (still cosmetic: they
// share one resolver by design, "ironing follows its interface", so a reader who wants
// them apart would need chameleon_build_support_resolvers' projection_lookup seam to
// learn about roles, which its own header comment explicitly says it has no reason to
// do). Always 0/0/0/0 on a zero-sample layer (the engine calls, and therefore every
// resolver, never run).
// v2.5g: base_cast_mm is this support layer's own base projection depth limit
// (chameleon_base_cast_mm, BrimFilament.hpp/.cpp - min(kBaseCastMaxMm, kBaseCastMaxLayers
// * representative object layer height); see that function's own header comment for the
// "which layer height" choice). Computed and logged unconditionally, even on a zero-
// sample layer (it depends only on contact_idx's own leading layer heights, not on
// band_idx/coplanar_wall_idx having any samples) - cheap (at most 4 double reads), and
// aids exactly the next GUI round's diagnosis the same way every other per-layer field
// here does: a VLH plate's base_cast_mm sequence directly shows whether the layer-count
// or the 1.0mm ceiling is binding at each height.
// (any list-valued field is empty-after-`=` when that set/vector/map is empty - e.g.
// "free_strict=" means no extruder is strictly free at this layer). One line per
// support layer of a mode-active object that reaches this pass' own per-layer body
// (i.e. every layer NOT skipped by the plate guard or the chameleon_interface_visited
// re-run guard - see chameleon_assign_support_interfaces' own per-layer loop for both -
// including a zero-sample layer, whose line has an empty wall_samples/buckets tail:
// "a contact/coplanar band was selected here but nothing in it sampled at all" IS the
// signal that discriminates mechanism (a) from a normal gate/vote outcome). A per-
// object "SUMMARY " line (field-for-field mirror of the existing BOOST_LOG_TRIVIAL info
// line further down this file) is appended once per object, after its last per-layer
// line - see that BOOST_LOG_TRIVIAL call site's own comment for why this duplicate
// exists.
static bool chameleon_debug_enabled()
{
    static const bool enabled = (std::getenv("CHAMELEON_DEBUG") != nullptr);
    return enabled;
}

static void chameleon_debug_log(const std::string &line)
{
    boost::filesystem::path log_dir = boost::filesystem::path(data_dir()) / "log";
    boost::system::error_code ec;
    if (!boost::filesystem::exists(log_dir, ec))
        boost::filesystem::create_directories(log_dir, ec); // best-effort - the fopen below just fails (and is skipped) if this didn't work
    boost::filesystem::path log_path = log_dir / "chamdbg_support.log";
    FILE *f = boost::nowide::fopen(log_path.string().c_str(), "a");
    if (f == nullptr)
        return;
    fputs(line.c_str(), f);
    fputc('\n', f);
    fclose(f);
}

static std::string chameleon_debug_format_mm(double v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%.2f", v);
    return std::string(buf);
}

static std::string chameleon_debug_format_ids(const std::set<unsigned> &ids)
{
    std::string out;
    for (unsigned id : ids) {
        if (!out.empty())
            out += ',';
        out += std::to_string(id);
    }
    return out;
}

static std::string chameleon_debug_format_indices(const std::vector<size_t> &indices)
{
    std::string out;
    for (size_t i : indices) {
        if (!out.empty())
            out += ',';
        out += std::to_string(i);
    }
    return out;
}

// per_layer: (band layer index -> per-extruder inserted-sample count), one entry per
// li visited by chameleon_assign_support_interfaces' union_layer_indices loop - see
// that call site's own comment for how this is built.
static std::string chameleon_debug_format_wall_samples(
    const std::vector<std::pair<size_t, std::map<unsigned, size_t>>> &per_layer)
{
    std::string out;
    for (const auto &entry : per_layer) {
        if (!out.empty())
            out += ';';
        out += "li" + std::to_string(entry.first) + ":";
        bool first = true;
        for (const auto &kv : entry.second) {
            if (!first)
                out += ',';
            out += "e" + std::to_string(kv.first) + "=" + std::to_string(kv.second);
            first = false;
        }
    }
    return out;
}

static std::string chameleon_debug_format_buckets(const std::vector<ChameleonBucketDebugEntry> &entries)
{
    std::string out;
    for (const ChameleonBucketDebugEntry &e : entries) {
        if (!out.empty())
            out += ';';
        out += "e" + std::to_string(e.extruder)
             + ":before=" + chameleon_debug_format_mm(e.length_before_mm)
             + ",after=" + chameleon_debug_format_mm(e.length_after_mm)
             + ",outcome=" + e.outcome
             + ",redirect=" + (e.redirected_into >= 0 ? std::to_string(e.redirected_into) : std::string("none"));
    }
    return out;
}

// Chameleon brim: walk one LayerRegion's perimeters (recursing into nested
// collections and unwrapping loops/multipaths to their leaf paths), adding
// every wall sample - shifted into plate coordinates - to wall_idx. The
// per-path extruder follows the same override rules PrintRegion::extruder()
// uses (1-based config values), converted to the 0-based scheme used
// throughout the chameleon-brim code (see task-3 report for the analysis).

// Chameleon P2/P2.1: per-region "color" extruder derivation (0-based) for a WALL path -
// wall_filament, then outer_wall_filament for the external perimeter. `is_external` is
// the erExternalPerimeter check for a wall PATH. Used by chameleon_collect_wall_samples'
// add_path lambda below (both the Part 1 brim wall index and the v2.1 coplanar lateral
// wall index feed off it). v2.1 final-review I3 fix: the projection (vertical-surface)
// path does NOT reuse this chain any more - a projected surface sample has no
// erExternalPerimeter concept and prints with the region's solid_infill_filament, not
// wall_filament - see chameleon_projection_region_extruder's own comment below for that
// derivation.
//
// v2.3 Task 2 (spec C8, root cause 6): calls PrintRegion::extruder() (PrintRegion.cpp:
// 18-29) directly instead of re-reading the raw wall_filament/outer_wall_filament config
// values by hand - a PrintRegion is reachable at every call site below (LayerRegion::
// region()), so this can never drift from the engine's own outer_wall_filament>0?outer:
// wall selection. extruder() never returns 0 for frExternalPerimeter/frPerimeter:
// wall_filament has config min=1 (PrintConfig.cpp) and painted regions always set it
// explicitly too (PrintApply.cpp:826-833) - outer_wall_filament's own min=0 is a REAL
// sentinel ("0 = follow walls"), already handled by extruder()'s internal ternary, not a
// gap. So the old own_extruder_0based fallback (reached only if wall_filament.value was
// <= 0, which config guarantees never happens) was unreachable dead code - removed here
// and threaded out of chameleon_collect_wall_samples/its three call sites below, since it
// no longer has anything to feed.
static unsigned chameleon_region_extruder(const PrintRegion &region, bool is_external)
{
    // v2.3 final-review M5 fix: defensive clamp against a hand-edited/legacy profile that
    // violates wall_filament's documented config min=1 and lets extruder() return 0 here -
    // well-formed configs can never reach this (min=1 confirmed at PrintConfig.cpp:3498,
    // painted regions always set it too, PrintApply.cpp:826-833), so this is pure defense-
    // in-depth, not a live bug. Without it the raw `- 1` (unsigned arithmetic) underflows
    // to 0xFFFFFFFF and that garbage value is used DIRECTLY as a bucket key/extruder id -
    // unlike the engine's own `- 1` sites (e.g. LayerRegion.cpp:151's this->extruder(role)
    // - 1), which feed ConfigOptionVector::get_at(), whose own underflow clamp silently
    // falls back to the 0th element (get_at's documented behavior, cited in that same
    // comment). std::max(1u, ...) buys back that same old own-extruder-fallback failure
    // mode here, for free, since chameleon has no get_at() call in this path to clamp it.
    return std::max(1u, region.extruder(is_external ? frExternalPerimeter : frPerimeter)) - 1;
}

// CHAMELEON_DEBUG (v2.5c diagnostic instrumentation): `sample_count_out`, when non-
// null, is threaded straight through to every WallSampleIndex::add_polyline call below
// (including the two recursive self-calls, so a nested collection's paths are counted
// too) - see that function's own header comment (WallSampleIndex.hpp) for the per-
// extruder accumulation this ultimately feeds. Default nullptr: every pre-v2.5c call
// site is unaffected.
static void chameleon_collect_wall_samples(const ExtrusionEntity* entity, const PrintRegion& region,
                                            const Point& shift, size_t object_key, WallSampleIndex& wall_idx,
                                            std::map<unsigned, size_t>* sample_count_out = nullptr)
{
    if (entity == nullptr)
        return;
    if (entity->is_collection()) {
        const auto* coll = static_cast<const ExtrusionEntityCollection*>(entity);
        for (const ExtrusionEntity* child : coll->entities)
            chameleon_collect_wall_samples(child, region, shift, object_key, wall_idx, sample_count_out);
        return;
    }

    auto add_path = [&](const ExtrusionPath& path) {
        if (path.polyline.points.empty())
            return;
        const unsigned extruder = chameleon_region_extruder(region, path.role() == erExternalPerimeter);

        Points shifted;
        shifted.reserve(path.polyline.points.size());
        for (const Point& pt : path.polyline.points)
            shifted.push_back(pt + shift);
        wall_idx.add_polyline(shifted, extruder, object_key, /*spacing_mm=*/0.8, sample_count_out);
    };

    if (const auto* path = dynamic_cast<const ExtrusionPath*>(entity)) {
        add_path(*path);
    } else if (const auto* multipath = dynamic_cast<const ExtrusionMultiPath*>(entity)) {
        for (const ExtrusionPath& path : multipath->paths)
            add_path(path);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(entity)) {
        for (const ExtrusionPath& path : loop->paths)
            add_path(path);
    }
}

// Chameleon P2.1 v2.1 final-review I3 fix: the projection branch resolves the PRINTED
// filament of a projected surface sample, which is NOT the same question
// chameleon_region_extruder answers for a wall path. The surface the support interface
// touches is the model's bottom shell, and the pipeline prints that shell with the
// region's solid_infill_filament (ToolOrdering.cpp's LayerTools::solid_infill_filament /
// PrintRegion::extruder(frSolidInfill|frTopSolidInfill), PrintRegion.cpp:18-35), not
// wall_filament - painted regions set wall/solid/sparse together so the two only diverge
// under a manual filament mapping (wall_filament != solid_infill_filament), exactly the
// mismatch this feature exists to remove. wall_filament/outer_wall_filament are NEVER
// consulted here - those stay chameleon_region_extruder's job, unchanged, for the LATERAL
// (wall-sample) path only.
//
// v2.3 Task 2 (spec C8, root cause 6): calls PrintRegion::extruder(frSolidInfill)
// directly (PrintRegion.cpp:18-29) - a PrintRegion is reachable at the one call site
// below (LayerRegion::region()) - instead of the old hand-rolled "solid_infill_filament
// if set, else sparse_infill_filament" read. That raw read MISSED a real engine
// behavior: PrintRegion::extruder(frSolidInfill) routes through sparse_infill_filament
// whenever this region's sparse_infill_density == 100% (internal_solid_infill_uses_
// sparse_filament, PrintRegion.cpp:10-13) - REGARDLESS of whether solid_infill_filament
// is also set (it always is, see below), because the engine actually prints that
// region's solid infill using sparse_infill_filament in that case. The old code's
// "solid, else sparse" fallback chain only ever took the sparse branch when
// solid_infill_filament read as 0, which - now that extruder() is called directly -
// never happens anyway: both options have config min=1 (PrintConfig.cpp) and painted
// regions always set both explicitly too (PrintApply.cpp:826-833), so the old
// own_extruder_0based last-resort fallback (reached only if BOTH read <= 0) was also
// unreachable dead code. Both issues are fixed by routing through the one canonical
// PrintRegion::extruder() call instead of re-deriving its logic by hand.
// v2.4 (spec A): this function and the two below it (chameleon_build_projection_views,
// chameleon_projection_extruder_from_view) were nearest_surface's own vertical-
// projection resolver glue; v2.4 deleted nearest_surface's only caller
// (chameleon_assign_support_interfaces' else-arm) but deliberately did NOT delete
// these - kept as v2.5 upward-cast scaffolding for IRONING + TOP INTERFACES (see
// docs/superpowers/specs/2026-08-30-support-match-v24-design.md's "E. Non-changes"
// section). v2.5e (this task): LIVE again - chameleon_assign_support_interfaces' own
// projection_lookup lambda (see that function's per-layer loop) calls
// chameleon_projection_extruder_from_view below, which calls this. ProjectionLayerView
// (BrimFilament.hpp), chameleon_pick_projection_region (BrimFilament.hpp/.cpp), and
// their existing unit tests needed no changes for this - only their CALLER was ever
// missing.
static unsigned chameleon_projection_region_extruder(const PrintRegion &region)
{
    // v2.3 final-review M5 fix: same defensive underflow clamp as
    // chameleon_region_extruder above, and for the same reason - solid_infill_filament/
    // sparse_infill_filament both have config min=1 (well-formed configs never reach 0
    // here), but chameleon reads the raw `- 1` directly as a bucket key/extruder id with
    // no get_at()-style clamp downstream to catch a hand-edited/legacy profile's 0.
    // EdgeSlicer surface filaments: the projected surface is the bottom skin of the part above the
    // support, which prints with bottom_surface_filament (0 = the outer wall's filament) now. Where
    // that is the solid infill filament (the bottom keys at 0 and wall == solid infill) this is the
    // same id as before, apart from the 100% sparse density quirk described above, which applies to
    // internal solid infill only and never to the bottom skin.
    return unsigned(std::max(1, bottom_surface_filament_1based(region.config()))) - 1;
}

// v2.2 Task 2 (spec C5, root cause 4): mirrors Support/SupportMaterial.cpp:57's
// `#define SUPPORT_MATERIAL_MARGIN 1.2` - the margin the support generator itself grows
// interface CONTACT polygons by beyond the overhang (root cause 4: "interface contact
// polygons are grown up to SUPPORT_MATERIAL_MARGIN (1.2mm) + support_expansion beyond
// the overhang, so samples over small features [...] land outside lslices"). That
// #define is file-local (never exported via a header), so this is a deliberate VALUE
// mirror, not a shared symbol - and deliberately NOT named `SUPPORT_MATERIAL_MARGIN`
// itself, because two other unrelated same-named macros already exist in this codebase
// and neither is the one this margin story is about: PrintObject.cpp:4421 #defines the
// same name to the same value (1.2) for a completely different purpose (bridge-edge
// removal, remove_bridges_from_contacts); Support/SupportCommon.cpp:39's own same-named
// macro is 1.5, a different margin for a different purpose (its own bridge-edge/loop-
// line offsetting). Giving this one a distinct name avoids ever confusing it with either.
static constexpr double CHAMELEON_PROJECTION_MARGIN_MM = 1.2;

// Chameleon P2.1 v2.1 final-review M1 fix: build the ProjectionLayerView list for a
// projection band ONCE per support layer instead of once per 0.8mm sample point. Layer/
// LayerRegion can't be built standalone (private/protected ctors, PrintObject-owned
// storage - see the T2 report), so the geometric selection itself stays delegated to
// chameleon_pick_projection_region (BrimFilament.hpp/.cpp, unit-tested with hand-built
// ExPolygons); this function is just the Layer/LayerRegion -> ProjectionLayerView glue,
// now factored out of the per-sample resolver so the caller (chameleon_assign_support_
// interfaces) can call it once per support layer and capture the result by reference in
// its interface_resolver lambda. `band_layer_indices` must already be ordered lowest
// layer first (the order select_layers_in_band/select_contact_layers return). Every
// container this builds (`out_view` and its per-region pointer vectors) holds ExPolygon
// POINTERS only, never copies polygon geometry - see BrimFilament.hpp's
// ProjectionLayerView comment. `out_view_layers` is parallel to `out_view` (same index),
// kept for extruder resolution after chameleon_pick_projection_region reports a hit.
//
// v2.2 Task 2 (spec C5): also builds each layer's expanded_lslices/expanded_lslices_
// bboxes here - ONCE per band layer, same hoisting rationale as the rest of this view.
// Offset amount is CHAMELEON_PROJECTION_MARGIN_MM + this object's own support_expansion
// (mirrors the support generator's own contact-polygon growth - see
// Support/SupportMaterial.cpp:1395's xy_expansion, added to the same margin). Unlike
// lslices/region_slice_polys above, expanded_lslices IS a copy (offset_ex produces new
// geometry, not aliased storage), so this is the one part of the view that isn't free.
// v2.5e: LIVE - called once per support layer from chameleon_assign_support_interfaces'
// per-layer loop, over `contact_idx` (the contact-band layers only, mirroring
// nearest_surface's pre-v2.4 own `band_layer_indices` argument here); see
// chameleon_projection_region_extruder's own banner comment above.
static void chameleon_build_projection_views(const PrintObject &object,
                                              const std::vector<size_t> &band_layer_indices,
                                              std::vector<ProjectionLayerView> &out_view,
                                              std::vector<const Layer *> &out_view_layers)
{
    const auto &layers = object.layers();
    const float margin_scaled = float(scale_(CHAMELEON_PROJECTION_MARGIN_MM + object.config().support_expansion.value));

    out_view.clear();
    out_view_layers.clear();
    out_view.reserve(band_layer_indices.size());
    out_view_layers.reserve(band_layer_indices.size());

    for (size_t li : band_layer_indices) {
        if (li >= layers.size())
            continue; // defensive: bail on out-of-range input rather than crash
        const Layer *layer = layers[li];
        if (layer == nullptr)
            continue;

        ProjectionLayerView lv;
        lv.lslices        = &layer->lslices;
        lv.lslices_bboxes = &layer->lslices_bboxes;

        // v2.2 Task 2 (spec C5): margin-ring geometry for this band layer, computed
        // once here rather than once per sample point (see the function comment).
        lv.expanded_lslices = offset_ex(layer->lslices, margin_scaled);
        lv.expanded_lslices_bboxes.reserve(lv.expanded_lslices.size());
        for (const ExPolygon &expoly : lv.expanded_lslices)
            lv.expanded_lslices_bboxes.push_back(get_extents(expoly));

        lv.region_slice_polys.reserve(layer->regions().size());
        lv.region_bottom_polys.reserve(layer->regions().size());
        for (const LayerRegion *lr : layer->regions()) {
            std::vector<const ExPolygon *> slice_polys;
            std::vector<const ExPolygon *> bottom_polys;
            if (lr != nullptr) {
                for (const Surface &s : lr->slices.surfaces)
                    slice_polys.push_back(&s.expolygon);
                for (const Surface &s : lr->fill_surfaces.surfaces)
                    if (s.is_bottom())
                        bottom_polys.push_back(&s.expolygon);
            }
            lv.region_slice_polys.push_back(std::move(slice_polys));
            lv.region_bottom_polys.push_back(std::move(bottom_polys));
        }

        out_view.push_back(std::move(lv));
        out_view_layers.push_back(layer);
    }
}

// Chameleon P2.1 (v2.1 spec: "vertical projection is primary" for interface entities;
// see docs/superpowers/specs/2026-08-30-support-match-v2-design.md). For one 0.8mm
// sample point p (object coordinates, no instance shift - same convention as
// chameleon_collect_wall_samples above), resolve the extruder of the model surface
// directly above it, against an ALREADY-BUILT `view`/`view_layers` pair (v2.1
// final-review M1 fix: chameleon_build_projection_views above builds these once per
// support layer; this function no longer builds anything, so it's cheap to call once per
// sample point as before). Returns false, leaving out_extruder unwritten, when no band
// layer's lslices cover p - the caller (Task 3) then falls through to the lateral rule.
//
// Extruder resolution: v2.1 final-review I3 fix - chameleon_projection_region_extruder
// above (routes through PrintRegion::extruder(frSolidInfill), v2.3 Task 2 spec C8), NOT
// chameleon_region_extruder (wall_filament-based; still used unchanged by the lateral/
// wall-sample path). A projected surface sample has no erExternalPerimeter concept
// either way - "is this the region's external perimeter path" doesn't apply to a bare
// fill surface - so outer_wall_filament was never, and is still never, consulted here.
//
// v2.3 Task 2 (spec C8): the object_default_extruder parameter this function used to take
// is gone - it only ever fed chameleon_projection_region_extruder's own last-resort
// fallback, which spec C8 established is unreachable dead code (PrintRegion::extruder()
// never returns 0 for frSolidInfill; see that function's own comment above), so there is
// nothing left here for a caller-supplied default to fall back to.
//
// Perf: O(band layers x regions) per call now that the view is prebuilt (was O(band
// layers x regions x islands) per call before M1). Layer::lslices_bboxes is precomputed
// once at slicing time (PrintObjectSlice.cpp), long before this pass runs, so the AABB
// gate inside chameleon_pick_projection_region is free.
// v2.5e: LIVE - wrapped in a small `bool(const Point&, unsigned&)` lambda
// (chameleon_assign_support_interfaces' own projection_lookup local) and passed into
// BrimFilament.hpp's chameleon_build_support_resolvers, whose interface_resolver tries
// this before falling through to the nearest-wall vote; see
// chameleon_projection_region_extruder's own banner comment above.
static bool chameleon_projection_extruder_from_view(const std::vector<ProjectionLayerView> &view,
                                                      const std::vector<const Layer *> &view_layers,
                                                      const Point &p,
                                                      unsigned &out_extruder,
                                                      // v2.5g: forwarded verbatim to chameleon_pick_projection_region's
                                                      // own `layer_limit` (BrimFilament.hpp/.cpp) - default unbounded, so
                                                      // every pre-v2.5g call site (interface/ironing's projection_lookup
                                                      // below) is byte-identical to before. base_projection_lookup
                                                      // (chameleon_assign_support_interfaces, below) is the only caller
                                                      // that ever passes a real limit - see that lambda's own comment.
                                                      size_t layer_limit = std::numeric_limits<size_t>::max(),
                                                      // Optional: receives the object layer the hit is on.
                                                      const Layer **out_hit_layer = nullptr)
{
    size_t hit_layer = 0, hit_region = 0;
    if (!chameleon_pick_projection_region(view, p, hit_layer, hit_region, layer_limit))
        return false; // no band layer's lslices cover p -> caller falls through to lateral

    if (hit_layer >= view_layers.size())
        return false; // defensive: cannot happen (hit_layer indexes `view`, built 1:1 with view_layers)
    const LayerRegionPtrs &regions = view_layers[hit_layer]->regions();
    if (hit_region >= regions.size() || regions[hit_region] == nullptr)
        return false; // defensive: cannot happen (hit_region indexes the same regions() this view was built from)

    const LayerRegion &lr = *regions[hit_region];
    out_extruder = chameleon_projection_region_extruder(lr.region());
    if (out_hit_layer != nullptr)
        *out_hit_layer = view_layers[hit_layer];
    return true;
}

// BBS: map print object with its first layer's first extruder
std::map<ObjectID, unsigned int> getObjectExtruderMap(const Print& print) {
    std::map<ObjectID, unsigned int> objectExtruderMap;
    for (const PrintObject* object : print.objects()) {
        // Orca #17655: a chosen brim filament owns the object's brim (1-based, like the wall filaments below).
        if (object->config().brim_filament_id.value > 0) {
            objectExtruderMap.insert(std::make_pair(object->id(), (unsigned int)object->config().brim_filament_id.value));
        }
        // BBS
        else if (object->object_first_layer_wall_extruders.empty()){
            unsigned int objectFirstLayerFirstExtruder = print.config().filament_diameter.size();
            auto firstLayerRegions = object->layers().front()->regions();
            if (!firstLayerRegions.empty()) {
                for (const LayerRegion* regionPtr : firstLayerRegions) {
                    if (regionPtr->has_extrusions())
                        objectFirstLayerFirstExtruder = std::min(objectFirstLayerFirstExtruder,
                          regionPtr->region().extruder(frExternalPerimeter));
                }
            }
            objectExtruderMap.insert(std::make_pair(object->id(), objectFirstLayerFirstExtruder));
        }
        else {
            objectExtruderMap.insert(std::make_pair(object->id(), object->object_first_layer_wall_extruders.front()));
        }
    }
    return objectExtruderMap;
}

// Chameleon P2: this object's default extruder (0-based) - the fallback interface
// extruder when support_interface_filament is unset (0 = "current filament"). v2.3
// Task 2 (spec C8) removed this value's other former use, chameleon_collect_wall_
// samples' own_extruder_0based last-resort parameter - PrintRegion::extruder() never
// actually needs a caller-supplied default (see chameleon_region_extruder's own
// comment above), so that use was unreachable dead code. Deliberately NOT read from
// PrintObject::object_first_layer_wall_extruders
// (getObjectExtruderMap's memoized path above): that field is only populated once
// ToolOrdering::collect_extruders runs (ToolOrdering.cpp ~851), which for this pass is
// always still in the future - see chameleon_assign_support_interfaces' call site in
// Print::process, sited before psWipeTower constructs ToolOrdering. Recomputing directly
// here (mirroring getObjectExtruderMap's own fresh-compute branch) keeps the value
// deterministic and independent of whatever a prior process() run may have left behind.
static unsigned chameleon_object_default_extruder(const Print &print, const PrintObject &object)
{
    if (object.layers().empty())
        return 0;
    unsigned int best = (unsigned int) print.config().filament_diameter.size(); // sentinel: none found
    for (const LayerRegion *lr : object.layers().front()->regions())
        if (lr->has_extrusions())
            best = std::min(best, lr->region().extruder(frExternalPerimeter));
    return (best > 0 && best < (unsigned int) print.config().filament_diameter.size()) ? best - 1 : 0;
}

// v2.3 Task 1 (spec C1): true when ANY enabled, non-deleted mixed-filament row on the
// plate has its own gradient interpolation on (MixedFilament::gradient_enabled) - used
// below to skip chameleon_collect_layer_filaments' object/layer walk entirely rather
// than attempt it. A gradient (or, more generally, a comma-grouped manual-pattern
// mixed row - see MixedFilamentManager::resolve_perimeter's per-wall-loop-index
// resolution, LayerRegion.cpp:73-76) row means a single region's TRUE per-layer, and
// even per-WALL-LOOP, filament can vary in ways LayerRegion::extruder(role) alone (a
// single scalar per role) cannot represent - ToolOrdering's own collect_extruders only
// gets this right by running resolve_mixed with full per-layer-index/mixed-manager
// context, which doesn't exist yet at this point in the pipeline (this pass runs
// before ToolOrdering is even constructed - see chameleon_object_default_extruder's
// own comment above for the same "still in the future" constraint). Skipping here is
// deliberately conservative: every support layer's free-extruder lookup then returns
// empty, so every bucket falls back to the gate's NORMAL tier only - inert, not wrong.
static bool chameleon_mixed_gradient_active(const Print &print)
{
    for (const MixedFilament &mf : print.mixed_filament_manager().mixed_filaments())
        if (mf.enabled && !mf.deleted && mf.gradient_enabled)
            return true;
    return false;
}

// v2.3 Task 1 (spec C1): once-per-pass "free extruder" table build - the object/layer
// walk feeding BrimFilament.hpp's pure LayerFilamentTable/build_layer_filament_table
// (see that function's own doc comment for the merge semantics this only supplies raw
// samples to). Skipped entirely (empty table) when chameleon_mixed_gradient_active
// above is true. Otherwise: for every object NOT a shared-object copy (mirrors the
// skip in chameleon_assign_support_interfaces' own per-object loop below - a copy's
// layers() alias the same Layer* vector as the object it was copied from, so walking
// it again would only re-record the same z/extruder samples, harmlessly but
// pointlessly), every object layer, every region on that layer: LayerRegion::extruder
// (role) is read directly (NOT PrintRegion::extruder - LayerRegion's own override
// already folds in painted-region/effective-filament resolution, see LayerRegion.cpp:
// 86-100) for frExternalPerimeter AND frPerimeter (a region's outer_wall_filament
// override can differ from its own wall_filament, so both must be checked - missing
// the inner-wall-only filament would under-report which extruders are genuinely
// "already here") when the layer has any perimeters, and for frSolidInfill/frInfill
// when it has any fills. A role read of 0 (PrintRegion::extruder's own "follow the
// object default" convention, PrintRegion.cpp:18-35) contributes nothing - this table
// only ever records an EXPLICIT non-zero per-region filament assignment, not a scalar
// default that could still mean any extruder depending on context.
//
// `only` (by-object sequence): restrict the walk to that one object. A sequential print prints
// each object on its own, so an extruder that some OTHER object uses at this z is not already
// active here and must not count as free.
static LayerFilamentTable chameleon_collect_layer_filaments(const Print &print, const PrintObject *only = nullptr)
{
    if (chameleon_mixed_gradient_active(print))
        return {};

    std::vector<std::pair<double, unsigned>> raw;
    for (const PrintObject *object : print.objects()) {
        if (object == nullptr || object->get_shared_object() != nullptr)
            continue;
        if (only != nullptr && object != only)
            continue;
        for (const Layer *layer : object->layers()) {
            if (layer == nullptr)
                continue;
            for (const LayerRegion *lr : layer->regions()) {
                if (lr == nullptr)
                    continue;
                if (!lr->perimeters.entities.empty()) {
                    for (FlowRole role : { frExternalPerimeter, frPerimeter }) {
                        const unsigned int ext = lr->extruder(role);
                        if (ext > 0)
                            raw.emplace_back(layer->print_z, ext - 1);
                    }
                }
                if (!lr->fills.entities.empty()) {
                    for (FlowRole role : { frSolidInfill, frInfill }) {
                        const unsigned int ext = lr->extruder(role);
                        if (ext > 0)
                            raw.emplace_back(layer->print_z, ext - 1);
                    }
                }
            }
        }
    }
    return build_layer_filament_table(std::move(raw));
}

// Support filament matching, "visible surface" rule (fix/support-filament-matching-paint-brim).
//
// One wall piece of an object layer that a support can actually stand against: a wall path
// clipped to the ring within one external-perimeter width of the layer's outline, tagged with
// the filament that prints it (0-based, chameleon_region_extruder).
struct ChameleonWallPiece
{
    Polyline polyline;
    unsigned extruder;
};

static void chameleon_collect_wall_polylines(const ExtrusionEntity *entity, const PrintRegion &region,
                                             std::map<unsigned, Polylines> &out)
{
    if (entity == nullptr)
        return;
    if (entity->is_collection()) {
        for (const ExtrusionEntity *child : static_cast<const ExtrusionEntityCollection *>(entity)->entities)
            chameleon_collect_wall_polylines(child, region, out);
        return;
    }
    auto add_path = [&](const ExtrusionPath &path) {
        if (path.polyline.points.size() < 2)
            return;
        out[chameleon_region_extruder(region, path.role() == erExternalPerimeter)].emplace_back(path.polyline.points);
    };
    if (const auto *path = dynamic_cast<const ExtrusionPath *>(entity)) {
        add_path(*path);
    } else if (const auto *multipath = dynamic_cast<const ExtrusionMultiPath *>(entity)) {
        for (const ExtrusionPath &path : multipath->paths)
            add_path(path);
    } else if (const auto *loop = dynamic_cast<const ExtrusionLoop *>(entity)) {
        for (const ExtrusionPath &path : loop->paths)
            add_path(path);
    }
}

// The visible walls of one object layer. A part that is multi-material painted all over while its
// volume is assigned a different filament (the typical CAD import: the paint is right, the
// assignment is not) slices into a painted claim along the surface and the unpainted base region
// inside it. With a bounded paint depth the base region gets its own loop of EXTERNAL perimeter
// along that colour boundary, deep inside the part, printed in the assigned filament; every inner
// wall is inside the part too. None of that can be seen, and none of it can touch a support - but
// before this rule all of it was a wall sample, and on the reported part the assigned filament
// carried nearly half of the samples in every contact band (CHAMELEON_DEBUG), so nearest-wall votes
// under a painted overhang picked the invisible colour. Only wall paths inside the ring within one
// external-perimeter width of Layer::lslices (the merged outline of every region) are kept. Should
// clipping leave nothing (degenerate geometry), the unclipped walls are returned, so this rule
// never turns a layer that had samples into a zero-sample one.
static std::vector<ChameleonWallPiece> chameleon_visible_wall_pieces(const Layer &layer)
{
    std::map<unsigned, Polylines> by_extruder;
    coord_t                       ext_width = 0;
    for (const LayerRegion *lr : layer.regions()) {
        if (lr == nullptr || lr->perimeters.entities.empty())
            continue;
        ext_width = std::max(ext_width, coord_t(lr->flow(frExternalPerimeter).scaled_width()));
        chameleon_collect_wall_polylines(&lr->perimeters, lr->region(), by_extruder);
    }

    std::vector<ChameleonWallPiece> out;
    if (by_extruder.empty())
        return out;
    if (ext_width > 0 && !layer.lslices.empty()) {
        // Everything deeper than one external-perimeter width inside the outline.
        const ExPolygons interior = offset_ex(layer.lslices, -float(ext_width));
        for (const auto &[extruder, polylines] : by_extruder)
            for (Polyline &pl : interior.empty() ? Polylines(polylines) : diff_pl(polylines, interior))
                if (pl.points.size() >= 2)
                    out.push_back({ std::move(pl), extruder });
    }
    if (out.empty())
        for (auto &[extruder, polylines] : by_extruder)
            for (Polyline &pl : polylines)
                out.push_back({ std::move(pl), extruder });
    return out;
}

// The filament with the most visible wall length over `pieces` (ties -> lowest id). False when
// there is none.
static bool chameleon_dominant_wall_extruder(const std::vector<const std::vector<ChameleonWallPiece> *> &pieces,
                                             unsigned                                                    &out)
{
    std::map<unsigned, double> length;
    for (const std::vector<ChameleonWallPiece> *layer_pieces : pieces)
        for (const ChameleonWallPiece &piece : *layer_pieces)
            length[piece.extruder] += piece.polyline.length();
    bool   found = false;
    double best  = 0.;
    for (const auto &[extruder, len] : length)
        if (!found || len > best) { // std::map is ordered, so a tie keeps the lower id
            found = true;
            best  = len;
            out   = extruder;
        }
    return found;
}

// Chameleon P2.1: support match pass (renamed from "interface partition pass" - v2.1
// resolves BOTH support roles now, see docs/superpowers/specs/2026-08-30-support-match-
// v2-design.md's "Decision rules" section for the original binding contract; v2.4 (spec
// A, docs/superpowers/specs/2026-08-30-support-match-v24-design.md) simplified the
// per-layer resolution rule itself to a single mode - see below; v2.6 then replaced the
// resulting two-valued enum with a plain checkbox, since a single mode is what it always
// was). For every object opted into support_filament_matching (v2.4: nearest_surface's
// OWN vertical-projection-primary/lateral-fallback MODE was REMOVED outright, GUI A/B
// round 2 verdict: it still mixed layers even in large single-color areas even after
// v2.2/v2.3's fixes, leaving nearest_wall as the sole non-manual mode this checkbox now
// simply turns on or off), per
// support layer: all three roles - interface (erSupportMaterialInterface), base
// (erSupportMaterial), and ironing (erIroning, "ironing follows its interface": erIroning
// entities are the ironed top surface of a matched interface run, not a role with its own
// independent rule) - are resolved by nearest-wall voting: brim_vote, k=1, UNCAPPED
// (max_dist_mm=0) - "the nearest wall segment wins outright, no distance limit, no
// weighted vote" (spec C8).
//
// v2.5e (upward cast, GUI round 6/7 - user directive from the v2.4 nearest_surface-drop
// decision: "the projection machinery is retained as scaffolding for exactly this")
// covered interface/ironing; v2.5f (GUI round 7 continued - user's standing fidelity
// ruling: "a support sample with model surface within the contact band directly above
// takes that surface's color") extends the SAME rule to base:
// DECISION RULE - a support sample with a model surface directly above it (within the
// contact band) takes THAT surface's color - it will abut it, or supports toward it;
// walls are the tiebreaker ONLY for samples with nothing overhead. Concretely: ALL
// THREE ROLES now resolve PROJECTION FIRST - the model surface directly above a sample,
// via chameleon_build_projection_views/chameleon_projection_extruder_from_view below
// (the nearest_surface-era machinery this comment used to describe as "kept, currently
// unused" before v2.5e revived it) - falling through to a nearest-wall vote only when
// the projection misses (no band layer's lslices cover the sample), and further to that
// vote's own empty-index fallback_extruder return when its index has no samples at all.
// Interface and ironing (via interface_resolver/ironing_resolver, wired identically -
// "ironing follows its interface") fall through to the v2.5d nearest-wall vote against
// `band_idx` (the coplanar+contact-band union) - unchanged since v2.5e. Base (v2.5f,
// this task) falls through to `coplanar_wall_idx` instead - same shape, narrower
// electorate - because a base/wrap run with NOTHING above it still abuts a wall AT ITS
// OWN Z (the wrap case), never the contact band above; that is "base votes same-layer
// walls" in the ruling's own wording, and it is the reason base was left UNCHANGED
// through v2.5e even though this task makes it no longer walls-ONLY. Root cause for
// extending this to base at all: TREE support is ~99% base role (v2.5f forensics: 592mm
// interface vs 191,556mm base on the reference plate) - v2.5e's fix alone covered only
// the thin interface skin, leaving the visible bulk of a support column voting coplanar
// under a painted overhang start. Taper note: at a tapering wall the margin-ring rescue
// pass (chameleon_pick_projection_region PASS 2, BrimFilament.hpp/.cpp) can now resolve
// a base wrap sample to the upper layer's color up to CHAMELEON_PROJECTION_MARGIN_MM
// (1.2mm) early, the same way it already could for interface/ironing since v2.5e -
// accepted per the same fidelity ruling (colors switch TOWARD the upcoming paint); the
// v2.5d coplanar-only fix for base's WALL VOTE is unaffected (it is the fallthrough
// tier, reached only on a genuine projection miss), so the old multi-layer bleed-upward
// defect that fix targeted cannot return through this path. The actual resolver-
// construction wiring for all three roles - the part this decision rule governs - lives
// in BrimFilament.hpp/.cpp's chameleon_build_support_resolvers (v2.5d final-review I1
// fix: pulled out specifically so a unit test can pin this wiring, not just the
// underlying brim_vote/partition_support_entities primitives it composes) - see that
// function's own header comment for the full three-tier fallback chain, the taper note
// in full, and the reasoning behind its `projection_lookup` seam. This per-layer loop's
// job is now just to build band_idx/coplanar_wall_idx/the projection view (unchanged
// from before) and hand them to that function.
//
// All three roles are still partitioned via three calls to the SAME
// partition_support_entities engine (T1/v2.2 Task 3) - interface first (role_filter =
// erSupportMaterialInterface), then base (role_filter = erSupportMaterial), then ironing
// (role_filter = erIroning, reusing ironing_resolver/fallback_extruder/vote_params -
// ironing_resolver being the SAME callable as interface_resolver, per the rule above) -
// sharing ONE SupportLayer::interface_by_extruder
// map (T1 storage), which v2.2 Task 1 then gates/trims as a whole via ONE
// apply_bucket_caps call per layer (spec C1-C3: length-ranked distinct-extruder cap with
// hysteresis, NOT a switch-count budget - see apply_bucket_caps' own doc comment in
// BrimFilament.hpp for the full rationale; order among the three partition_support_entities
// calls only matters for log/counter bookkeeping, not correctness: each call only ever
// touches entities whose role() matches its own role_filter). v2.2 Task 3 (spec C7) also
// makes each of these three calls vote any role-eligible NESTED collection (collapsed
// role() == that call's role_filter) as one whole unit instead of leaving it invisible to
// the matcher entirely (spec root cause 6) - see partition_support_entities' own doc
// comment in BrimFilament.hpp.
//
// Must run after generate_support_material has completed for every object - fresh or
// copied from a shared/cached object - and before ToolOrdering/psWipeTower construction,
// so the per-support-layer registration block in ToolOrdering.cpp (~698-721) - which reads
// interface_by_extruder at ctor time, keyed by extruder regardless of which role(s) are
// mixed within it - sees the finished result (see the call site below for exactly where
// this sits in the pipeline; unlike Part 1's brim pass, no post-hoc union hack is needed
// because this pass always runs first).
//
// Off (checkbox unchecked / single extruder): this function returns
// immediately without touching support_fills or interface_by_extruder on ANY object -
// byte-identical gcode is a hard requirement (spec's off-mode purity). By-object sequence
// used to be "off" too, which is why the checkbox did nothing on sequential plates and their
// support kept printing in whatever filament happened to be active - layer by layer the
// part's assigned filament (still used for its unpainted core) and its painted one, mixed.
// A sequential print prints each object with its own tool ordering (ToolOrdering(const
// PrintObject&) registers interface_by_extruder exactly like the plate-wide one), so the pass
// now runs for it as well; the only by-object difference is that the free-extruder table is
// built per object (chameleon_collect_layer_filaments' `only`). Print::apply already
// regenerates the support of opted-in objects when print_sequence changes, so no partition
// made under one sequence survives into the other. The
// `support_filament_matching.value` gate (below) is the WHOLE opt-in - v2.4 deleted the
// second per-object mode branch that gate used to feed (the old `nearest_wall_mode`
// local and its else-arm), and v2.6 replaced the manual/nearest_wall enum itself with
// this plain bool, so every object that opts in takes the identical path below, no
// per-object branching left.
// The support layers' matched buckets and residual filament, keyed by 0-based filament ids that may
// name a mixed row: re-key them by the physical filament ToolOrdering schedules for a support
// filament of that id on the layer (resolve_mixed_for_print_object, with the object layer index
// ToolOrdering stamps on the support layer). Physical ids are left alone, so a re-run is a no-op.
static void chameleon_resolve_mixed_support_extruders(const Print &print, PrintObject &object)
{
    const size_t num_physical = print.config().filament_diameter.size();
    if (num_physical == 0 || print.mixed_filament_manager().mixed_filaments().empty())
        return;
    const auto &object_layers = object.layers();
    for (SupportLayer *support_layer : object.support_layers()) {
        int layer_index = 0;
        for (size_t i = 0; i < object_layers.size() && object_layers[i]->print_z <= support_layer->print_z + EPSILON; ++i)
            layer_index = int(i);
        auto physical = [&](unsigned extruder_0based) -> unsigned {
            if (extruder_0based < num_physical)
                return extruder_0based;
            const unsigned resolved = resolve_mixed_for_print_object(object, extruder_0based + 1, layer_index,
                                                                     float(support_layer->print_z), float(support_layer->height));
            // A row that resolves to nothing usable (deleted, or no physical component): the first filament.
            return resolved >= 1 && resolved <= num_physical ? resolved - 1 : 0;
        };
        if (support_layer->chameleon_residual_extruder >= 0)
            support_layer->chameleon_residual_extruder = int(physical(unsigned(support_layer->chameleon_residual_extruder)));
        if (std::none_of(support_layer->interface_by_extruder.begin(), support_layer->interface_by_extruder.end(),
                         [num_physical](const auto &kv) { return kv.first >= num_physical; }))
            continue;
        std::map<unsigned, ExtrusionEntityCollection> resolved;
        for (auto &[extruder, bucket] : support_layer->interface_by_extruder) {
            const unsigned target = physical(extruder);
            auto           it     = resolved.find(target);
            if (it == resolved.end())
                resolved.emplace(target, std::move(bucket));
            else
                it->second.append(std::move(bucket.entities));
        }
        support_layer->interface_by_extruder = std::move(resolved);
    }
}

static void chameleon_assign_support_interfaces(Print &print)
{
    if (print.extruders().size() <= 1)
        return;
    const bool by_object = print.config().print_sequence == PrintSequence::ByObject;

    PrintObjectPtrs &objects  = print.objects_mutable();

    // CHAMELEON_DEBUG (v2.5c diagnostic instrumentation): checked ONCE per pass
    // invocation, here - not per object, not per layer, not per sample - so every
    // downstream site below gates its own extra work behind this single bool instead
    // of re-checking getenv itself. See the CHAMELEON_DEBUG header comment above
    // chameleon_collect_wall_samples for the log destination/line format this feeds.
    const bool chameleon_debug_on = chameleon_debug_enabled();

    // v2.3 Task 1 (spec C1): once per PASS (not once per object) - every object's walls/
    // solid/sparse infill contribute to the SAME free-extruder table, since the whole
    // point is "is some extruder already printing at this z ANYWHERE on the plate".
    // By-object sequence: built per object inside the loop instead (see the function comment).
    const LayerFilamentTable plate_filament_table = by_object ? LayerFilamentTable{} : chameleon_collect_layer_filaments(print);

    for (size_t obj_idx = 0; obj_idx < objects.size(); ++obj_idx) {
        PrintObject *object = objects[obj_idx];
        if (object == nullptr)
            continue;
        // v2.6: support_filament_matching.value is the WHOLE opt-in - a plain checkbox
        // now that (v2.4) nearest_surface was gone and nearest_wall was the only other
        // enum value left, so there was no longer a second mode to pick between below.
        // Every guard/step below this point (shared-object skip, plate guard, visited
        // flag, apply_bucket_caps, storage, emission, logging) applies uniformly to
        // every opted-in object.
        if (!object->config().support_filament_matching.value)
            continue;
        // Side stabilizers alone leave support layers behind with no supports or interface: there
        // is nothing for filament matching to assign, and it must not run on them.
        if (!object->has_support_material())
            continue;
        if (object->layers().empty() || object->support_layers().empty())
            continue;
        // C1 fix, guard (a): a shared-object copy's support_layers() aliases the SAME
        // SupportLayer* vector as the object it was copied from (copy_layers_from_shared_object,
        // Print.cpp: m_support_layers = m_shared_object->support_layers()). The shared
        // source object is processed earlier in this same loop (need_slicing_objects are
        // sliced/support-generated before any copy resolves its shared_object, and
        // Print::process's copy_layers_from_shared_object loop runs before this pass), so
        // its layers are already partitioned/marked by the time we would reach this copy.
        // Skip it outright: cheap, and avoids re-walking every layer only to hit the
        // per-layer chameleon_interface_visited guard below on each one.
        if (object->get_shared_object() != nullptr)
            continue;
        // Ultra (support groups, plan 2026-09-02 Stage 3 3.7): a support group that pins its own
        // support-interface filament writes the very same SupportLayer::interface_by_extruder map
        // this pass owns. Letting both run would make the result depend on which ran last, so the
        // explicit per-part assignment wins and Chameleon stands down for this object.
        // The user-visible warning that says so is raised from PrintObject::generate_support_
        // material(), not here: this pass runs after every object step has finished (see the call
        // site at the end of Print::process), so no PrintObjectStep is active and
        // active_step_add_warning() would have nowhere to put it - m_step_active is -1 there,
        // which its own assert says must not happen and which Release builds do not catch.
        if (object->has_support_group_interface_filament())
            continue;

        // By-object sequence: this object's own free-extruder table (see the function comment).
        const LayerFilamentTable layer_filament_table = by_object ? chameleon_collect_layer_filaments(print, object) : plate_filament_table;

        // Visible walls per object layer (chameleon_visible_wall_pieces), built on first use: a
        // support layer reads its coplanar layer and a contact band of ~16 layers above it, so
        // every object layer is read by many support layers.
        std::vector<std::vector<ChameleonWallPiece>> visible_walls(object->layers().size());
        std::vector<char>                            visible_walls_done(object->layers().size(), 0);
        auto visible_walls_of = [&](size_t li) -> const std::vector<ChameleonWallPiece> & {
            if (!visible_walls_done[li]) {
                visible_walls[li]       = chameleon_visible_wall_pieces(*object->layers()[li]);
                visible_walls_done[li]  = 1;
            }
            return visible_walls[li];
        };
        auto dominant_visible_wall = [&](const std::vector<size_t> &layer_indices, unsigned &out) {
            std::vector<const std::vector<ChameleonWallPiece> *> pieces;
            pieces.reserve(layer_indices.size());
            for (size_t li : layer_indices)
                if (li < object->layers().size())
                    pieces.push_back(&visible_walls_of(li));
            return chameleon_dominant_wall_extruder(pieces, out);
        };

        // The object's surface filament: the filament with the most VISIBLE wall length, sampled
        // over up to 64 evenly spread layers. It replaces chameleon_object_default_extruder (the
        // lowest filament id among first-layer regions with ANY extrusion, infill included) as the
        // object-wide last resort: on a part painted all over in B but assigned A, the unpainted
        // core region still prints infill in A on the first layer, so "lowest id" handed support
        // that nothing else resolved to A whenever A < B. The old value is kept only for an object
        // with no walls at all.
        unsigned object_surface_extruder = chameleon_object_default_extruder(print, *object);
        {
            std::vector<size_t> sample_layers;
            const size_t        n    = object->layers().size();
            const size_t        step = std::max<size_t>(1, n / 64);
            for (size_t li = 0; li < n; li += step)
                sample_layers.push_back(li);
            dominant_visible_wall(sample_layers, object_surface_extruder);
        }

        // Per support layer, a "don't care" support role (support_filament / support_interface_
        // filament = 0) falls back to the SURFACE filament around that layer instead of one
        // object-wide id: the dominant visible wall filament of the layers the support layer is
        // coplanar with, else of its contact band, else the object's surface filament. An
        // explicitly configured filament stays the fallback for its role, as before.
        const bool interface_dontcare = object->config().support_interface_filament.value <= 0;
        const bool base_dontcare      = object->config().support_filament.value <= 0;

        // The filaments this object's parts are ASSIGNED (0-based; 0 in the config means the
        // first filament). See the projection lookups below for what they are needed for.
        std::set<unsigned> assigned_extruders;
        for (const ModelVolume *volume : object->model_object()->volumes)
            if (volume != nullptr && volume->is_model_part())
                assigned_extruders.insert(unsigned(std::max(1, volume->extruder_id()) - 1));

        // Per object layer, built on first use: a sample index of its visible walls.
        std::map<const Layer *, size_t> layer_index_of;
        for (size_t li = 0; li < object->layers().size(); ++li)
            layer_index_of.emplace(object->layers()[li], li);
        std::vector<std::unique_ptr<WallSampleIndex>> visible_wall_index(object->layers().size());
        auto visible_wall_index_of = [&](size_t li) -> const WallSampleIndex & {
            if (!visible_wall_index[li]) {
                visible_wall_index[li] = std::make_unique<WallSampleIndex>();
                for (const ChameleonWallPiece &piece : visible_walls_of(li))
                    visible_wall_index[li]->add_polyline(piece.polyline.points, piece.extruder, obj_idx);
            }
            return *visible_wall_index[li];
        };

        // Painted-part rule for the upward projection (see the projection lookups below): the
        // projection resolves the region directly above a support sample, on `hit_layer`. When
        // that region prints in one of the object's ASSIGNED filaments and no visible wall of that
        // same layer does, it is the unpainted core of a painted part showing through - the paint
        // claim is only so deep, and where it does not cover an underside the core prints its
        // own filament there. On a part imported with the wrong assigned filament and painted
        // over, that filament is exactly the one the support must not take: the sample takes
        // the filament of the nearest visible wall of the hit layer instead - the paint around
        // that underside. An assigned filament that IS on a visible wall of the hit layer (an
        // unpainted part, the unpainted half of a partly painted one) and any painted region's
        // filament are kept. Returns false (a miss) only if the layer has no visible wall at all.
        auto resolve_core_hit = [&](const Layer *hit_layer, const Point &p, unsigned &extruder) -> bool {
            if (hit_layer == nullptr || assigned_extruders.count(extruder) == 0)
                return true;
            const auto it = layer_index_of.find(hit_layer);
            if (it == layer_index_of.end())
                return true;
            for (const ChameleonWallPiece &piece : visible_walls_of(it->second))
                if (piece.extruder == extruder)
                    return true;
            const auto nearest = visible_wall_index_of(it->second).knn(p, 1);
            if (nearest.empty())
                return false;
            extruder = nearest.front().first->extruder;
            return true;
        };
        auto layer_surface_extruder = [&](const std::vector<size_t> &coplanar, const std::vector<size_t> &contact) {
            unsigned e = object_surface_extruder;
            if (!dominant_visible_wall(coplanar, e))
                dominant_visible_wall(contact, e);
            return e;
        };

        // Spec-mandated fallback: the object's resolved interface extruder, mirroring
        // ToolOrdering's own scalar computation (ToolOrdering.cpp ~709) for the case
        // where no per-layer match beats it. (Object-level value: logging and the per-layer
        // default below; each support layer resolves its own, see layer_surface_extruder.)
        const unsigned fallback_extruder = !interface_dontcare
            ? unsigned(object->config().support_interface_filament.value - 1)
            : object_surface_extruder;
        // v2.1 base fallback: mirrors ToolOrdering's own BASE scalar computation
        // (ToolOrdering.cpp ~704: extruder_support = resolve_mixed(object.config().
        // support_filament.value, ...)) the same APPROXIMATE way the interface fallback
        // above mirrors ToolOrdering's interface scalar (~709) - a plain 1-based-to-
        // 0-based scalar read of the config value, not resolve_mixed's per-layer gradient-
        // mix resolution (that's the "mixed filament" gradient-printing feature, orthogonal
        // to this pass's role-mixing). Good enough for a last-resort default when no
        // per-point match beats it, same as the interface case.
        const unsigned base_fallback_extruder = !base_dontcare
            ? unsigned(object->config().support_filament.value - 1)
            : object_surface_extruder;

        // Ascending object-layer TOP z values, for select_contact_layers (VLH-safe: keyed
        // by z overlap, not index arithmetic).
        std::vector<double> layer_print_zs;
        layer_print_zs.reserve(object->layers().size());
        for (const Layer *layer : object->layers())
            layer_print_zs.push_back(layer->print_z);

        const double first_layer_top_z = object->slicing_parameters().first_print_layer_height;

        BrimVoteParams vote_params;
        vote_params.fallback_extruder = fallback_extruder;
        // object_area left empty: every wall sample below carries this object's own
        // ordinal as object_key, so BrimVoteParams::object_area's cross-object tie-break
        // (Part 1's multi-object plate scenario) never applies here.

        // v2.3 Task 1 (spec C6): support-pass-only overrides of two run-building
        // tunables - Part 1's own BrimVoteParams (the brim pass' own object, built
        // separately in Print::process's brim call site further down this file) never
        // touches this `vote_params` instance, so its defaults (max_runs=4,
        // min_run_mm=2.0) stay exactly what they were for brim. Support fills sample
        // far more numerous, far shorter runs per layer than a single long brim loop
        // ever does - many short ring/lattice segments crossing sector boundaries every
        // layer, not one continuous perimeter - so brim's max_runs=4/min_run_mm=2.0
        // guard, tuned for a handful of long brim loops, throttled support's own
        // legitimate per-sector matched runs down to noise. max_runs=8/min_run_mm=1.6
        // give support twice the run budget and a tighter absorb floor, sized to the
        // smaller branch-scale buckets C1's gate rework above now admits (5-30mm ring
        // arcs, 20-60mm small interfaces) instead of brim's long-loop scale.
        // sample_mm stays 0.8 and max_extruders (an apply_bucket_caps call-site
        // argument, not a BrimVoteParams field) stays 2 - spec C6 only touches these
        // two fields.
        vote_params.max_runs   = 8;
        vote_params.min_run_mm = 1.6;
        // v2.3 final-review M4 fix: support-pass-only opt-in to split_polyline_core's
        // ring-seam merge (spec C7, BrimVoteParams::merge_ring_seam, default false) - set
        // HERE, on the shared vote_params instance, before every per-role BrimVoteParams
        // copy (v2.5e: interface_wall_params/base_wall_params, built inside BrimFilament.
        // hpp/.cpp's chameleon_build_support_resolvers now, not inline here) is made from
        // it, so every support engine call keeps the seam merge exactly as before this
        // fix. Part 1's own brim vote_params (built
        // independently, further down this file) never touches this field, so it stays
        // false there and the merge is unreachable for brim loops - restoring the "Part 1
        // brim behavior stays byte-identical" contract the merge previously violated.
        vote_params.merge_ring_seam = true;

        // v2.4 (spec A): the gap-aware lateral cap (outer_wall_width_mm/
        // support_nozzle_diameter_mm/support_line_width_mm/lateral_cap_mm, formerly
        // computed here) was v2.2 Task 2's fix for nearest_surface's OWN lateral/base
        // resolver, which capped how far a support skin could reach for a coplanar wall
        // (BrimVoteParams.max_dist_mm). nearest_wall's resolver has never used a
        // distance cap (max_dist_mm stays 0 = uncapped, spec C8) - "nearest wall wins
        // outright, no distance limit" - so this glue has no caller left now that
        // nearest_surface's else-arm is gone. gap_aware_lateral_cap_mm itself
        // (BrimFilament.hpp/.cpp) is NOT deleted - pure function, unit-tested there,
        // kept for the same v2.5 upward-cast reason as the projection machinery (see
        // this function's own header comment above).
        //
        // v2.2 Task 1 (spec C1-C3): this object's hysteresis state - the extruder set
        // apply_bucket_caps committed on the PREVIOUS support layer that reached the
        // engine calls. Empty at object start. Threaded through every iteration of the
        // loop below; only the guards that `continue` BEFORE the engine calls (plate,
        // already-visited, zero-sample) leave it unchanged.
        // v2.3 Task 1 (spec C2): a layer that DOES reach the engine calls no longer
        // always overwrites `prev_kept` unconditionally - chameleon_update_prev_kept
        // (BrimFilament.hpp/.cpp) decides per-layer whether to commit, retain-for-one-
        // more-layer, or clear to empty; `prev_kept_retained_last_layer` is that pure
        // function's own decay-counter state, carried alongside prev_kept itself.
        std::set<unsigned> prev_kept;
        bool                prev_kept_retained_last_layer = false;
        // v2.3 Task 3 (spec C5): this object's descend-hysteresis state - see
        // BrimVoteParams::descended_last_layer's own comment (BrimFilament.hpp) and
        // partition_support_entities' collection branch (BrimFilament.cpp) for the full
        // mechanism. Threaded through this loop the SAME way prev_kept is (synced into
        // vote_params before the engine calls each iteration that reaches them), but
        // REPLACED wholesale - not merged - after those calls run each layer: a column
        // is only ever written into descended_this_layer (below) the layer it actually
        // descends, so a column that doesn't re-qualify simply has no entry going into
        // the NEXT layer - immediate full-threshold reversion, no multi-layer grace like
        // C2's prev_kept retention (the spec only asked for "halved if descended LAST
        // layer", not a decaying grace).
        DescendColumnMap descended_last_layer;
        size_t layers_partitioned  = 0;
        size_t layers_zero_sample  = 0;
        // v2.2 Task 1: replaces the old cumulative_switches/layers_reverted/escalated
        // counters (deleted with the >3 whole-layer revert and >20 per-object
        // escalation, C1-C2 - a switch-boundary tally never measured the real per-layer
        // cost). These count actual apply_bucket_caps outcomes instead.
        size_t buckets_dropped_min_benefit      = 0; // C3 gate: bucket total length < its tier floor (v2.3 Task 1: 12mm normal / 3mm free)
        // v2.4 Task C (spec C): free-tier SUBSET of buckets_dropped_min_benefit above -
        // cheap to split out (apply_bucket_caps' gate loop already computes `is_free`
        // per bucket, BrimFilament.cpp) and answers a triage question the combined total
        // can't: "did the claw fix's free-tier window still fail to rescue enough
        // length, or is 12mm-normal-tier churn the dominant drop cause?" Normal-tier
        // drops are buckets_dropped_min_benefit - buckets_dropped_min_benefit_free, not
        // tracked as its own field since it's one subtraction away.
        size_t buckets_dropped_min_benefit_free = 0;
        size_t buckets_trimmed_cap              = 0; // C1 trim: bucket ranked below the top 2
        // v2.5a Task 2 (spec item 2, residual-paint fix): SUBSET of the two counters
        // above - how many of those gated/trimmed buckets landed inside a surviving
        // MATCHED bucket (apply_bucket_caps' nearest-centroid redirect) rather than
        // falling all the way back to residual support_fills. Always <=
        // buckets_dropped_min_benefit + buckets_trimmed_cap; the gap between them is
        // the legacy no-survivor fallback count (still residual, same as pre-v2.5a).
        size_t buckets_redirected               = 0;
        // v2.5b (spec: "free-extruder trim exemption"): how many buckets skipped the
        // C1 trim entirely because their extruder was already paying for a toolchange
        // at THIS layer's own z from model geometry (apply_bucket_caps'
        // free_extruders_exempt argument, strict-coincidence set below) - triage
        // signal for "is the trim exemption actually firing on this plate".
        size_t buckets_exempt_kept              = 0;
        // Raw matched-run counts (NOT switch-boundary/cap accounting - purely
        // informational, mirrors partition_support_entities' own return value) per
        // role, summed across every layer that reached the engine calls.
        size_t interface_runs_matched = 0;
        size_t base_runs_matched      = 0;
        // v2.2 Task 3 (spec C6): third role's own raw matched-run count, same
        // informational-only accounting as the two above. A whole nested collection
        // moved by C7 doesn't contribute to this (partition_support_entities only
        // counts split-run boundaries), so this undercounts relative to "how much
        // ironing actually matched" whenever C7 moves a collection - documented, not a
        // bug: nothing downstream keys caps off this number (v2.2 Task 1 already made
        // that true for interface/base too).
        size_t ironing_runs_matched   = 0;
        // v2.5e: per-object totals of the per-layer proj_hits/proj_misses debug counts
        // (see the CHAMELEON_DEBUG header comment above for the field's own meaning) -
        // summed here the same way the raw matched-run counts above are, so the SUMMARY/
        // BOOST_LOG_TRIVIAL lines carry an object-wide "how often did the upward cast
        // actually resolve a sample" signal without a triage reader needing to sum every
        // per-layer line themselves. Accumulated unconditionally (cheap integer adds),
        // same as every other counter in this block - only the LOGGING of them is gated
        // behind chameleon_debug_on/BOOST_LOG_TRIVIAL's own severity filter. v2.5f: this
        // pair's own totals now include base's share too (see the CHAMELEON_DEBUG header
        // comment's v2.5f paragraph) - `interface_proj_hits`/`interface_proj_misses`
        // keeps its v2.5e name for grep-stability across log history, but as of this task
        // it is an ALL-ROLES total, not an interface-only one; base_proj_hits/
        // base_proj_misses just below is the isolated per-role breakdown this task adds.
        size_t interface_proj_hits    = 0;
        size_t interface_proj_misses  = 0;
        // v2.5f (v2.5e review M3 fix, base half): base's own isolated share of the
        // totals above, accumulated the same way - see the per-layer snapshot site
        // (proj_hits_before_base, further down in this function) for how this is
        // isolated out of the shared counters without teaching chameleon_build_support_
        // resolvers' projection_lookup seam about roles.
        size_t base_proj_hits         = 0;
        size_t base_proj_misses       = 0;

        // Plate layers (see the plate guard below), resolved after this loop once the layer above
        // them has its final colours.
        std::vector<SupportLayer *> plate_layers;

        for (SupportLayer *support_layer : object->support_layers()) {
            if (support_layer == nullptr || support_layer->support_fills.entities.empty())
                continue;
            // Plate guard: the first support layer (touching the build plate) is never
            // partitioned - never split its plate adhesion, and its geometry stays in
            // support_fills where the brim, skirt and first-layer island code read it. It is
            // not left to "don't care" any more either (that printed the support brim pads in
            // whatever filament the first layer happened to start with - neither the part's nor
            // the support's): see the plate-layer block after this loop.
            if (support_layer->print_z <= first_layer_top_z + EPSILON) {
                plate_layers.push_back(support_layer);
                continue;
            }
            // C1 fix, guard (b): this layer was already visited by an earlier pass over
            // the SAME SupportLayer object - either the shared source this object's copy
            // aliases (belt-and-suspenders backstop for guard (a) above, in case that
            // ordering assumption is ever violated by a future refactor), or an earlier
            // Print::process() run whose posSupportMaterial fast-pathed to done (so
            // support_fills still carries that run's mutations: matched originals deleted,
            // fallback-voted runs re-inserted/re-split at vote boundaries). Re-voting
            // those already-mutated runs is not idempotent: the re-split resamples from a
            // different phase and can report shorter/fewer per-bucket runs than pass 1
            // really found even though pass 1's apply_bucket_caps already merged the
            // excess back (defeating its length ranking - see the "re-run undercounts"
            // unit test's own comment for the mechanism), or come back non-empty and
            // overwrite interface_by_extruder outright, silently dropping pass 1's
            // matched geometry (it lives nowhere else - removed from support_fills by
            // design). Skip unconditionally instead of re-running.
            if (support_layer->chameleon_interface_visited)
                continue;

            // v2.3 Task 1 (spec C3): sync vote_params.prev_kept to THIS layer's current
            // hysteresis state BEFORE the resolvers below copy vote_params by value
            // (interface_wall_params/base_wall_params, both `= vote_params`) - those
            // copies are taken fresh every iteration of this loop, but `vote_params`
            // itself is constructed ONCE per OBJECT, above this loop, so without this
            // line every layer's resolvers would see whatever prev_kept happened to be
            // set at object-start (empty) forever, never the value this loop updates at
            // the bottom of each iteration. Also feeds the three
            // partition_support_entities calls' own `p` argument further down (still
            // `vote_params` itself, unchanged), which is what vote_collection_as_unit's
            // own tie path reads for C7 whole-collection votes.
            vote_params.prev_kept = prev_kept;

            // v2.3 Task 3 (spec C5): synced the same way, same reason - vote_params is
            // constructed once per OBJECT, this loop updates descended_last_layer once
            // per LAYER, so without this every layer's engine calls would see whatever
            // descended_last_layer happened to be at object-start (empty) forever.
            vote_params.descended_last_layer = descended_last_layer;

            // v2.3 Task 1 (spec C1): this layer's free-extruder set - the once-per-pass
            // z-table's WINDOWED lookup at this support layer's own print_z. Resolved
            // once per layer (not per bucket) since it depends only on z, feeds the
            // apply_bucket_caps call at the tail of this iteration.
            //
            // v2.4 Task B (spec B, the claw fix): down_mm/up_mm replace the old exact-z
            // query - a white claw wall that exists only in the contact band ABOVE its
            // support column (z, z + kContactBandMm] was never "free" at the support
            // layer's OWN z under strict coincidence, even though the vote above (a)/(b)
            // samples that same band; every short white bucket then faced the 12mm
            // normal-tier floor and merged back to fallback. down_mm = support_layer->
            // height (interval-overlap correction, mirroring coplanar_idx's own
            // rationale above, for unsynced support/object layer grids); up_mm =
            // kContactBandMm - the SAME constant contact_idx's own select_contact_layers
            // call uses (hoisted, BrimFilament.hpp) - so free-eligibility covers exactly
            // the band the vote can actually match against, no more and no less.
            const std::set<unsigned> free_extruders = chameleon_layer_free_extruders(
                layer_filament_table, support_layer->print_z,
                /*down_mm=*/support_layer->height, /*up_mm=*/kContactBandMm);

            // v2.5b (spec: "free-extruder trim exemption"): a SECOND, STRICTER free-
            // extruder query for apply_bucket_caps' new free_extruders_exempt argument
            // below - deliberately NOT the same `free_extruders` set above. See
            // apply_bucket_caps' own doc comment (BrimFilament.hpp) for the full
            // rationale; short version: up_mm = 0.0 here (vs. kContactBandMm above)
            // because the trim exemption's whole premise is "this bucket's toolchange
            // is already free AT THIS LAYER", which is only true when the extruder is
            // already going to land in THIS support layer's own LayerTools from model
            // geometry (ToolOrdering.cpp's collect_extruders, ~734-736, deduped against
            // model geometry by sort_remove_duplicates/remove_duplicates_preserve_order,
            // ~870-874) - true only for an extruder that prints AT this exact z
            // somewhere on the plate, never for one that only prints on a HIGHER object
            // layer inside the contact band above (the up-window's own reach). down_mm
            // stays support_layer->height, unchanged from free_extruders above - that
            // term only corrects for THIS layer's own z-thickness / unsynced object-
            // layer grids, it doesn't reach into the future the way up_mm does, so it
            // stays part of the "strict, this-layer-only" query too.
            const std::set<unsigned> free_extruders_exempt = chameleon_layer_free_extruders(
                layer_filament_table, support_layer->print_z,
                /*down_mm=*/support_layer->height, /*up_mm=*/0.0);

            // (a) Contact-band layers: v2.0-style band (support_top_z, support_top_z +
            // kContactBandMm]) - unioned below with the coplanar band (b) into ONE
            // wall-sample index (v2.2 Task 4, spec C8; v2.4 spec A made this the only
            // path, deleting nearest_surface's separate use of this list for a
            // projection view - see this function's own header comment).
            std::vector<size_t> contact_idx = select_contact_layers(layer_print_zs, support_layer->print_z, kContactBandMm);

            // v2.5g (spec: "base projection depth limit" - GUI round 8): this support
            // layer's own base_cast_mm, honestly derived from the ACTUAL heights of its
            // leading contact_idx layers (contact_idx is already ascending/lowest-first -
            // see chameleon_base_cast_mm's own header comment in BrimFilament.hpp for why
            // MINIMUM-of-the-first-few rather than the first layer alone or an average),
            // not a config scalar. Only the first kBaseCastMaxLayers entries are ever
            // read - chameleon_base_cast_mm itself only ever looks at that many - so this
            // reserves/collects at most 4 doubles per support layer regardless of how
            // deep contact_idx runs. Empty contact_idx (support above the model's own top
            // walls - the same case coplanar_wall_idx already tolerates) yields an empty
            // `contact_layer_heights` and base_cast_mm = 0.0, which correctly zeroes out
            // base_view_count below.
            std::vector<double> contact_layer_heights;
            contact_layer_heights.reserve(std::min(contact_idx.size(), kBaseCastMaxLayers));
            for (size_t i = 0; i < contact_idx.size() && i < kBaseCastMaxLayers; ++i)
                contact_layer_heights.push_back(object->layers()[contact_idx[i]]->height);
            const double base_cast_mm = chameleon_base_cast_mm(contact_layer_heights);

            // (b) Coplanar lateral band: object layers whose z-INTERVAL OVERLAPS this
            // support layer's OWN span (print_z - height, print_z] - v2.1's "any support
            // within 1mm of a wall at its own layer matches that wall" rule (spec's
            // Decision rules, "Lateral rule - all roles").
            //
            // v2.1 final-review I2 fix: select_layers_overlapping_span, not
            // select_layers_in_band - this band is only ONE support-layer tall, so a
            // pure top-z-in-band test can miss an object layer whose walls flank the
            // band even though its own top overshoots hi_z (unsynced support/object
            // layer grids, variable layer height). The contact band above (contact_idx,
            // select_contact_layers -> select_layers_in_band) is deliberately left
            // as-is: its kContactBandMm width is wider than any single layer, so the
            // top-z deviation the v2.0 review accepted for it still holds.
            std::vector<size_t> coplanar_idx = select_layers_overlapping_span(
                layer_print_zs, support_layer->print_z - support_layer->height, support_layer->print_z,
                // Raft-aware first-layer bottom (re-review N2): with a raft the object's
                // first layer starts well above the plate, and raft-level support layers
                // must not coplanar-match layer 0's walls.
                object->layers().front()->print_z - object->layers().front()->height);

            // v2.4 (spec A): un-nested from the old per-object mode branch - nearest_wall
            // is the only path left, so band_idx/coplanar_wall_idx/interface_resolver/
            // base_resolver are populated unconditionally below instead of by one of two
            // branches. interface_resolver/base_resolver/ironing_resolver (v2.5e) stay
            // std::function (not `auto`) since the three-engine-call tail further down
            // just calls them, agnostic to how they were built (chameleon_build_support_
            // resolvers, BrimFilament.hpp/.cpp, as of v2.5e - see that function's own
            // header comment for the wiring these three now come from). BrimVoteParams is
            // captured BY VALUE (cheap, immutable after construction) so it never
            // dangles; band_idx/coplanar_wall_idx/projection_view/projection_view_layers
            // are captured BY REFERENCE and so are declared here, at the per-layer scope
            // that outlives both the construction below and the engine calls that use
            // the resolvers.
            //
            // v2.5d (root cause fix, debug-log-driven - GUI round 5, transition zone z
            // 34.62-42.18): pre-v2.5d, interface AND base both voted against the SAME
            // single WallSampleIndex - the union of the coplanar layer and the 16-layer
            // contact band above it. That union is the RIGHT electorate for an interface
            // (an interface touches the surface ABOVE it, so the contact band's walls
            // are genuinely relevant), but WRONG for a base/wrap run, which abuts the
            // wall AT ITS OWN Z: the claw tapers, so a higher (whiter) wall's samples
            // land XY-inward - and, in the flattened 2D index, farther - while a teal
            // wall genuinely coplanar with a LOWER support layer can still sit XY-nearer
            // to a query point on a higher, white-zone layer. k=1 always picks the
            // nearest sample regardless of which band contributed it, so the teal wrap
            // bled upward past the diagonal paint transition even though every bucket
            // otherwise formed correctly (engine healthy, nothing gated). Fix: split the
            // single index into two - `band_idx` (unchanged: union of contact_idx and
            // coplanar_idx, still feeds interface/ironing) and `coplanar_wall_idx`
            // (coplanar_idx layers ONLY, feeds base) - so a base run only ever matches a
            // wall that is genuinely at its own z.
            WallSampleIndex                        band_idx;
            WallSampleIndex                        coplanar_wall_idx;
            bool                                    zero_sample = false;
            std::function<unsigned(const Point &)> interface_resolver;
            std::function<unsigned(const Point &)> base_resolver;
            std::function<unsigned(const Point &)> ironing_resolver;

            // v2.5e: the projection band's ProjectionLayerView list, built once per
            // support layer (below, inside the `!zero_sample` block) by
            // chameleon_build_projection_views over `contact_idx` ONLY (the contact-band
            // layers - mirrors nearest_surface's pre-v2.4 own usage of this same
            // function; NOT the coplanar+contact union band_idx votes against - a
            // projection answers "what's directly above", which is a contact-band
            // question, not a lateral one). Declared here (not inside the block below)
            // for the same "outlives the resolvers that reference it" reason band_idx/
            // coplanar_wall_idx are.
            std::vector<ProjectionLayerView> projection_view;
            std::vector<const Layer *>       projection_view_layers;

            // CHAMELEON_DEBUG: per-band-layer, per-extruder wall sample counts feeding
            // band_idx/coplanar_wall_idx below - the (a)-vs-(b) discriminator from the
            // round-4 refutation (progress.md v2.5a section): if a claw's own extruder
            // is ZERO here at its claw layers, the bucket dies at sampling/selection
            // (mechanism a), not at the vote or the gate. v2.5d: tracked SEPARATELY per
            // index now (debug_band_samples/debug_coplanar_samples) - see the loop below
            // for how a coplanar_idx layer contributes to both. Populated only when
            // chameleon_debug_on (see chameleon_collect_wall_samples' own trailing
            // parameter and WallSampleIndex::add_polyline's own comment) - an empty
            // vector plus one pointer check per li when off.
            std::vector<std::pair<size_t, std::map<unsigned, size_t>>> debug_band_samples;
            std::vector<std::pair<size_t, std::map<unsigned, size_t>>> debug_coplanar_samples;

            // v2.5e: this layer's projection hit/miss counts - see the CHAMELEON_DEBUG
            // header comment (proj_hits=/proj_misses=) for the full field meaning.
            // Incremented unconditionally by projection_lookup below (cheap integer add
            // per sample, same "always compute, only conditionally log" convention every
            // other counter in this loop already follows - see interface_proj_hits'/
            // interface_proj_misses' own per-object declaration comment above this
            // loop). v2.5f: base_resolver now shares this SAME pair too (it consults the
            // same projection_lookup, built once below and reused by all three role
            // resolvers) - the per-role snapshot that isolates base's own share back out
            // (proj_hits_before_base) sits at the base partition_support_entities call
            // site further down, not here, since only the caller of that specific engine
            // call knows "this is base's own turn".
            size_t debug_projection_hits   = 0;
            size_t debug_projection_misses = 0;

            // v2.2 Task 4 (spec C8): band_idx over the UNION of the contact-band layers
            // (a) and the coplanar layers (b) - dedupe via union_layer_indices
            // (BrimFilament.hpp/.cpp) so a layer index selected by both bands doesn't
            // double-weight its walls in brim_vote's 1/d^2 scoring. The projection view
            // (projection_view/projection_view_layers, declared above) is built
            // separately, below, over `contact_idx` alone - see this function's own
            // header comment (v2.5e section) for why interface/ironing consult both.
            //
            // v2.5d: single pass over the union - a layer that is ALSO in coplanar_idx
            // (membership tested via `coplanar_idx_set`, built once here since
            // coplanar_idx is already ascending/duplicate-free per
            // select_layers_overlapping_span's own contract) additionally samples into
            // coplanar_wall_idx, so a contact-band-only layer (contributes to band_idx
            // alone) is never charged the cost of a second, pointless lookup, and a
            // coplanar layer is sampled into both indices exactly once each.
            const std::set<size_t> coplanar_idx_set(coplanar_idx.begin(), coplanar_idx.end());
            for (size_t li : union_layer_indices(contact_idx, coplanar_idx)) {
                std::map<unsigned, size_t>  debug_band_li_counts;
                std::map<unsigned, size_t> *debug_band_li_counts_ptr = chameleon_debug_on ? &debug_band_li_counts : nullptr;
                // Visible walls only (chameleon_visible_wall_pieces): no inner walls, no colour-
                // boundary loops inside a painted part. Supports and walls share object
                // coordinates, so no instance shift.
                const std::vector<ChameleonWallPiece> &pieces = visible_walls_of(li);
                for (const ChameleonWallPiece &piece : pieces)
                    band_idx.add_polyline(piece.polyline.points, piece.extruder, obj_idx, /*spacing_mm=*/0.8, debug_band_li_counts_ptr);
                if (chameleon_debug_on)
                    debug_band_samples.emplace_back(li, std::move(debug_band_li_counts));

                if (coplanar_idx_set.count(li)) {
                    std::map<unsigned, size_t>  debug_coplanar_li_counts;
                    std::map<unsigned, size_t> *debug_coplanar_li_counts_ptr = chameleon_debug_on ? &debug_coplanar_li_counts : nullptr;
                    for (const ChameleonWallPiece &piece : pieces)
                        coplanar_wall_idx.add_polyline(piece.polyline.points, piece.extruder, obj_idx, /*spacing_mm=*/0.8, debug_coplanar_li_counts_ptr);
                    if (chameleon_debug_on)
                        debug_coplanar_samples.emplace_back(li, std::move(debug_coplanar_li_counts));
                }
            }

            // v2.5d: skip the whole layer (keep fallback, same as pre-v2.5d) only when
            // BOTH indices are empty - band_idx is a strict superset of coplanar_wall_idx
            // (every coplanar_idx layer is also a member of union_layer_indices(contact_
            // idx, coplanar_idx), so it is sampled into band_idx too; coplanar_wall_idx
            // non-empty therefore implies band_idx non-empty), so this condition can only
            // ever reduce to band_idx.empty() in practice - checked as an explicit `&&`
            // anyway (not relied on as a silent invariant) so a future change to either
            // selector's relationship fails safe rather than silently skipping a layer
            // that still had real interface/ironing geometry to match. A layer where
            // band_idx is non-empty but coplanar_wall_idx is empty - support above the
            // model's own top walls, nothing coplanar under it at all - is NOT skipped
            // here: interface/ironing still resolve normally against band_idx, and
            // base_resolver (built below) uniformly returns base_fallback_extruder for
            // that empty index (brim_vote's own empty-knn_result fallback, verified in
            // the "v2.5d: empty coplanar_idx..." unit test) - a real, deterministic
            // bucket like any other (v2.5c: fallback buckets too), not a special case.
            zero_sample = band_idx.empty() && coplanar_wall_idx.empty();

            // This layer's own "nothing matched" answer for a don't-care role (see
            // layer_surface_extruder above); an explicitly configured filament keeps its role.
            const unsigned layer_surface_extruder_id = layer_surface_extruder(coplanar_idx, contact_idx);
            const unsigned layer_fallback_extruder      = interface_dontcare ? layer_surface_extruder_id : fallback_extruder;
            const unsigned layer_base_fallback_extruder = base_dontcare ? layer_surface_extruder_id : base_fallback_extruder;
            vote_params.fallback_extruder = layer_fallback_extruder;

            // CHAMELEON_DEBUG: common per-layer line prefix, built once here so both the
            // zero-sample early-exit just below and the full engine-call path further
            // down emit the same fields - only the trailing `buckets=` segment differs
            // (a zero-sample layer never reaches apply_bucket_caps, so it logs an empty
            // buckets field instead of no line at all - "a contact/coplanar band was
            // selected here but nothing sampled anywhere in it" is itself part of the
            // (a)-mechanism signal this instrumentation exists to surface).
            std::string chameleon_debug_line;
            if (chameleon_debug_on) {
                chameleon_debug_line =
                    "obj="            + std::to_string(obj_idx) +
                    " print_z="       + chameleon_debug_format_mm(support_layer->print_z) +
                    " height="        + chameleon_debug_format_mm(support_layer->height) +
                    " fallback="      + std::to_string(layer_fallback_extruder) +
                    " base_fallback=" + std::to_string(layer_base_fallback_extruder) +
                    " free_windowed=" + chameleon_debug_format_ids(free_extruders) +
                    " free_strict="   + chameleon_debug_format_ids(free_extruders_exempt) +
                    // v2.5g: base's own projection depth limit for THIS layer - see this
                    // function's own header comment (base_cast_mm= field) for why this is
                    // logged unconditionally, ahead of the zero-sample early-exit below.
                    " base_cast_mm="  + chameleon_debug_format_mm(base_cast_mm) +
                    " contact_layers="  + chameleon_debug_format_indices(contact_idx) +
                    " coplanar_layers=" + chameleon_debug_format_indices(coplanar_idx) +
                    // v2.5d: split from the old single `wall_samples=` field -
                    // band_samples is band_idx's per-layer counts (interface/ironing's
                    // electorate, same shape/values the old field always had); coplanar_
                    // samples is coplanar_wall_idx's own (base's electorate, v2.5d new) -
                    // a claw layer whose coplanar_samples is empty for a color that IS
                    // present in band_samples is exactly the "base correctly excludes
                    // the contact-band-only wall" signal this split exists to surface.
                    " band_samples="     + chameleon_debug_format_wall_samples(debug_band_samples) +
                    " coplanar_samples=" + chameleon_debug_format_wall_samples(debug_coplanar_samples);
            }

            if (!zero_sample) {
                // v2.5e: build the projection view for THIS support layer's contact
                // band (contact_idx alone - see projection_view's own declaration
                // comment above) ONCE here, the same M1 hoisting rationale as band_idx/
                // coplanar_wall_idx's own per-layer sampling loop above - interface and
                // ironing's resolver consults chameleon_projection_extruder_from_view
                // once per 0.8mm sample point below (via projection_lookup), and
                // rebuilding this view per sample (offset_ex + per-region polygon-
                // pointer collection) would be wasteful.
                chameleon_build_projection_views(*object, contact_idx, projection_view, projection_view_layers);

                // v2.5g (spec: base projection depth limit): base_view_count is how many
                // of contact_idx's LEADING (lowest-first) entries fall within the
                // shallower base_cast_mm gap - i.e. top_z in (support_layer->print_z,
                // support_layer->print_z + base_cast_mm]. contact_idx is walked directly
                // (not re-selected via a second select_contact_layers call) since
                // projection_view/projection_view_layers were just built 1:1 over
                // contact_idx in that SAME order (chameleon_build_projection_views' own
                // contract, modulo defensive skips - see the clamp below) - "slicing the
                // vector prefix is the cheap honest form" (spec) only holds if contact_idx
                // really is ascending by top_z here, so that assumption is asserted, not
                // assumed: base_cast_mm <= kContactBandMm always (both are gaps measured
                // from the same support_layer->print_z origin), and select_layers_in_band
                // (which select_contact_layers calls) scans print_zs ascending and
                // appends in that same order, so the set of entries satisfying the
                // TIGHTER bound is necessarily contact_idx's own leading prefix - once one
                // entry's top_z exceeds base_cast_mm's threshold, every later (higher-z,
                // by the assert below) entry does too, so the loop can safely `break`
                // rather than scan the rest.
                size_t base_view_count = 0;
                while (base_view_count < contact_idx.size()) {
                    const double top_z = layer_print_zs[contact_idx[base_view_count]];
                    assert(base_view_count == 0 ||
                           top_z + EPSILON >= layer_print_zs[contact_idx[base_view_count - 1]]);
                    if (top_z > support_layer->print_z + base_cast_mm + EPSILON)
                        break;
                    ++base_view_count;
                }
                // Clamp to projection_view's own size: chameleon_build_projection_views
                // skips an out-of-range/null layer index defensively (never expected in
                // practice - see that function's own comment), which would otherwise let
                // a contact_idx-derived count outrun the parallel projection_view/
                // projection_view_layers vectors chameleon_projection_extruder_from_view's
                // `layer_limit` actually indexes into.
                base_view_count = std::min(base_view_count, projection_view.size());

                // v2.5e: projection_lookup wraps chameleon_projection_extruder_from_view
                // as the narrow `bool(const Point&, unsigned&)` seam chameleon_build_
                // support_resolvers (BrimFilament.hpp/.cpp) actually takes - see that
                // function's own header comment for why this boundary (rather than the
                // raw projection_view/projection_view_layers pair) is what got
                // extracted. Captures projection_view/projection_view_layers BY
                // REFERENCE (both outlive this lambda - same per-layer-scope lifetime
                // band_idx/coplanar_wall_idx already rely on). CHAMELEON_DEBUG: also
                // tallies debug_projection_hits/misses (see that pair's own declaration
                // comment above) - counted HERE, not inside chameleon_build_support_
                // resolvers, since a shared std::function/counter pair like this one
                // needs no role knowledge at all to tally correctly (v2.5f: now shared
                // by interface, ironing, AND base alike - see chameleon_build_support_
                // resolvers' own generic projection_lookup parameter's header comment
                // for why it deliberately has no reason to know which role is calling).
                // Per-role attribution (base_proj_hits/base_proj_misses), when it's
                // needed, is recovered further down by snapshotting these same shared
                // counters around the specific engine call that's currently running -
                // see proj_hits_before_base's own comment at that call site.
                //
                // Painted-part rule (fix/support-filament-matching-paint-brim): every hit goes
                // through resolve_core_hit (above the per-layer loop), so the unpainted core of a
                // painted part never hands its assigned filament to the support under it.
                std::function<bool(const Point &, unsigned &)> projection_lookup =
                    [&projection_view, &projection_view_layers, &debug_projection_hits,
                     &debug_projection_misses, &resolve_core_hit](const Point &p, unsigned &out_extruder) -> bool {
                        const Layer *hit_layer = nullptr;
                        const bool   hit       = chameleon_projection_extruder_from_view(
                            projection_view, projection_view_layers, p, out_extruder,
                            std::numeric_limits<size_t>::max(), &hit_layer) &&
                            resolve_core_hit(hit_layer, p, out_extruder);
                        if (hit)
                            ++debug_projection_hits;
                        else
                            ++debug_projection_misses;
                        return hit;
                    };

                // v2.5g (spec: base projection depth limit): base's OWN projection lookup
                // - same seam shape as projection_lookup above, same shared projection_
                // view/projection_view_layers (no second geometry build), but with
                // `layer_limit=base_view_count` forwarded to chameleon_projection_extruder_
                // from_view/chameleon_pick_projection_region (BrimFilament.hpp/.cpp) so
                // base can only ever hit a band layer within its own shallower reach - a
                // surface further away is invisible to this lookup even though the SAME
                // point would still hit via the unlimited `projection_lookup` above (that
                // is precisely interface/ironing's unchanged full-depth behavior). Tallies
                // into the SAME shared debug_projection_hits/misses pair projection_lookup
                // does (v2.5f precedent: these two counters have counted all three roles
                // combined since base's own projection tier was introduced; base's
                // isolated share is still recovered downstream via the existing before/
                // after snapshot around base's own partition_support_entities call,
                // unaffected by which of the two lookups actually produced the hit/miss).
                std::function<bool(const Point &, unsigned &)> base_projection_lookup =
                    [&projection_view, &projection_view_layers, base_view_count, &debug_projection_hits,
                     &debug_projection_misses, &resolve_core_hit](const Point &p, unsigned &out_extruder) -> bool {
                        const Layer *hit_layer = nullptr;
                        const bool   hit       = chameleon_projection_extruder_from_view(
                            projection_view, projection_view_layers, p, out_extruder, base_view_count, &hit_layer) &&
                            resolve_core_hit(hit_layer, p, out_extruder);
                        if (hit)
                            ++debug_projection_hits;
                        else
                            ++debug_projection_misses;
                        return hit;
                    };

                // v2.5e/v2.5f/v2.5g: the actual resolver-construction wiring - interface/
                // ironing try PROJECTION FIRST via projection_lookup (full contact-band
                // depth, unchanged), base via base_projection_lookup (v2.5g's shallower,
                // depth-limited view of the SAME underlying geometry) - each falling
                // through on a miss to its own nearest-wall vote (interface/ironing:
                // band_idx; base: coplanar_wall_idx, never band_idx) - lives in
                // BrimFilament.hpp/.cpp's chameleon_build_support_resolvers (v2.5d
                // final-review I1 fix: pulled out specifically so a unit test can pin
                // this wiring, not just the brim_vote/partition_support_entities
                // primitives it composes). See that function's own header comment for
                // the full decision rule, the v2.5f taper note, the v2.5g depth-limit
                // paragraph, and the k=1/max_dist_mm=0 role-param construction this call
                // replaces (formerly built inline, right here, pre-v2.5e).
                const ChameleonSupportResolvers resolvers = chameleon_build_support_resolvers(
                    band_idx, coplanar_wall_idx, projection_lookup, base_projection_lookup, vote_params,
                    layer_fallback_extruder, layer_base_fallback_extruder);
                interface_resolver = resolvers.interface_resolver;
                base_resolver      = resolvers.base_resolver;
                ironing_resolver   = resolvers.ironing_resolver;
            }

            if (zero_sample) {
                // Nothing to project onto / vote on for EITHER index (see the
                // zero_sample assignment above for why band_idx.empty() is the only way
                // both end up empty in practice) -> both roles' resolvers would
                // trivially return their own fallback for every sample; skip the
                // (pointless) engine calls and keep the whole layer on fallback, same as
                // v2.0's zero-sample skip. v2.2: this `continue` is BEFORE the engine
                // calls, so it's one of the "layers that skip partitioning" the
                // hysteresis contract (above) leaves prev_kept unchanged for.
                if (chameleon_debug_on)
                    chameleon_debug_log(chameleon_debug_line +
                        " proj_hits=0 proj_misses=0 proj_hits_base=0 proj_misses_base=0 buckets=");
                ++layers_zero_sample;
                // The support stays in support_fills; its don't-care roles print in this
                // layer's surface filament instead of whatever extruder is active
                // (SupportLayer::chameleon_residual_extruder).
                support_layer->chameleon_residual_extruder = int(layer_surface_extruder_id);
                support_layer->chameleon_interface_visited = true;
                continue;
            }

            // Three engine calls sharing ONE out map (spec: interface, then base, then
            // v2.2 Task 3's ironing). Each call only ever touches entities whose role()
            // matches its own role_filter (Task 1's partition_support_entities; v2.2
            // Task 3's C7 extends this to a nested collection's COLLAPSED role() too), so
            // running these sequentially over the same support_fills is safe: each call's
            // entities.swap() rebuild leaves every entity of a DIFFERENT role exactly
            // where it was for the next call to then walk.
            std::map<unsigned, ExtrusionEntityCollection> partitioned;
            // v2.3 Task 3 (spec C5): fresh accumulator for THIS layer's descends, shared
            // across all three calls below the same way `partitioned` itself is -
            // replaces `descended_last_layer` wholesale once this layer's processing
            // finishes (see the assignment further down, mirroring prev_kept's own
            // update site).
            DescendColumnMap descended_this_layer;

            const size_t interface_switches = partition_support_entities(support_layer->support_fills,
                erSupportMaterialInterface, layer_fallback_extruder, interface_resolver, vote_params, partitioned,
                &descended_this_layer);

            // v2.5f (v2.5e review M3 fix, base half): debug_projection_hits/misses are
            // shared by ALL THREE role resolvers now (base joined interface/ironing this
            // task - see that pair's own per-layer declaration comment above), so a
            // before/after snapshot taken around ONE specific engine call is how this
            // loop recovers that one role's own isolated share, without teaching
            // chameleon_build_support_resolvers' projection_lookup seam about roles
            // (its own header comment explains why that seam stays deliberately
            // generic). Safe with no extra synchronization: this per-layer loop, and the
            // per-object loop it lives inside (chameleon_assign_support_interfaces),
            // are both plain sequential `for` loops, not tbb::parallel_for - the three
            // partition_support_entities calls below run strictly one after another on
            // one thread, so nothing else can touch debug_projection_hits/misses between
            // this snapshot and the one right after base's own call.
            const size_t proj_hits_before_base   = debug_projection_hits;
            const size_t proj_misses_before_base = debug_projection_misses;

            const size_t base_switches = partition_support_entities(support_layer->support_fills,
                erSupportMaterial, layer_base_fallback_extruder, base_resolver, vote_params, partitioned,
                &descended_this_layer);

            // v2.5f: base's own isolated projection hit/miss count for THIS layer - see
            // proj_hits_before_base's own comment just above for the snapshot mechanism.
            // (debug_projection_hits/misses themselves are NOT reset here - they keep
            // accumulating through the ironing call below too, exactly as before v2.5f,
            // since the aggregate proj_hits=/proj_misses= log field is still meant to
            // cover every role combined.)
            const size_t base_proj_hits_this_layer   = debug_projection_hits   - proj_hits_before_base;
            const size_t base_proj_misses_this_layer = debug_projection_misses - proj_misses_before_base;

            // v2.2 Task 3 (spec C6, root cause 5): "ironing follows its interface" -
            // erIroning entities are the ironed top surface of a matched interface run,
            // not a role with its own independent vertical/lateral rule, so this call
            // reuses ironing_resolver/fallback_extruder/vote_params VERBATIM (same three
            // arguments the interface call above passes, modulo the resolver - "vote_
            // params_interface" in the plan/spec's own wording is this same shared
            // `vote_params`, not a separate object). v2.5e: ironing_resolver, not
            // interface_resolver directly - the two are the SAME callable by construction
            // (chameleon_build_support_resolvers, BrimFilament.hpp/.cpp - see
            // ChameleonSupportResolvers::ironing_resolver's own comment), so this is a
            // literal no-op change in behavior, but it is what actually exercises the
            // struct field a unit test pins, rather than silently relying on interface_
            // resolver and ironing_resolver happening to hold equal values. Runs BEFORE
            // apply_bucket_caps below, into the SAME `partitioned` map, so an ironing
            // bucket is gated/trimmed as part of the same per-layer distinct-extruder cap
            // as the interface/base buckets it shares an extruder with - not a separate
            // budget (v22-task-1-report.md's own concern for Task 3, confirmed still
            // correct: apply_bucket_caps' total_path_length_mm already recurses into any
            // nested collection a bucket might hold, per C7).
            const size_t ironing_switches = partition_support_entities(support_layer->support_fills,
                erIroning, layer_fallback_extruder, ironing_resolver, vote_params, partitioned,
                &descended_this_layer);

            interface_runs_matched += interface_switches;
            base_runs_matched      += base_switches;
            ironing_runs_matched   += ironing_switches;
            // v2.5e/v2.5f: accumulate this layer's projection hit/miss counts (already
            // fully tallied by now - interface, base, AND ironing's
            // partition_support_entities calls above have all finished sampling) into
            // the object-wide totals; see interface_proj_hits'/interface_proj_misses'
            // own declaration comment above this loop for why this pair is an ALL-ROLES
            // total as of v2.5f, not an interface-only one.
            interface_proj_hits   += debug_projection_hits;
            interface_proj_misses += debug_projection_misses;
            // v2.5f: base's own isolated share, accumulated the same way - see
            // base_proj_hits'/base_proj_misses' own per-object declaration comment.
            base_proj_hits   += base_proj_hits_this_layer;
            base_proj_misses += base_proj_misses_this_layer;

            // v2.2 Task 1 (spec C1-C3): replaces the old ">3 switch-boundaries -> whole-
            // layer revert" and ">20 cumulative -> per-object escalation" machinery
            // (deleted entirely, C2). Support fills are one ExtrusionPath per LINE, so a
            // switch-boundary count (interface_switches + base_switches above) trips on
            // ordinary boundary-crossing runs and has nothing to do with the toolchange
            // this layer actually pays for - the TRUE per-layer cost is the number of
            // DISTINCT matched extruders. apply_bucket_caps measures that directly and
            // degrades PARTIALLY instead of reverting the whole layer: it first gates
            // any bucket whose total matched path length is under the tier floor (v2.3
            // Task 1, spec C1: 12mm normal / 3mm for a FREE extruder - see
            // free_extruders above - replacing the old flat 40mm; a matched sliver isn't
            // worth a toolchange/purge, but a FREE one is already paying for that
            // toolchange anyway), then, only if more than 2 extruders' worth of geometry
            // survived the gate, trims to the 2 with the longest total length -
            // preferring whichever extruder(s) this object's PREVIOUS support layer
            // committed (`prev_kept`) outright over length (C1 hysteresis: stability up
            // the column, the fix for the alternating-stripe artifact a whole-layer
            // revert caused; v2.3 Task 1 spec C2 additionally halves the GATE's own
            // floor for a prev_kept bucket - see apply_bucket_caps' own doc comment).
            // Every dropped/trimmed bucket's geometry is redirected to the nearest
            // SURVIVING matched bucket (v2.5a: prints a real nearby matched color
            // instead of the residual don't-care path); only when NO bucket survives
            // does it merge back into support_fills (fallback) via the same ownership-
            // transferring append(ExtrusionEntitiesPtr&&) the old revert used - each
            // path still carries its true source role, so nothing is lost.
            //
            // v2.3 Task 1 (spec C2): captured BEFORE the call, since apply_bucket_caps
            // erases gated/trimmed buckets from `partitioned` in place - this is what
            // distinguishes "buckets existed pre-gate but were all gated away" (the
            // one-layer retention case) from "nothing was ever a candidate this layer"
            // (the uniform-fallback fast path, which must NOT retain) in
            // chameleon_update_prev_kept below.
            const bool had_buckets_pre_gate = !partitioned.empty();

            // CHAMELEON_DEBUG: per-bucket before/after/outcome accounting - see
            // ChameleonBucketDebugEntry's own doc comment (BrimFilament.hpp) and
            // apply_bucket_caps' own trailing parameter for what populates this.
            // nullptr when off, matching every other debug hook in this loop.
            std::vector<ChameleonBucketDebugEntry> chameleon_debug_bucket_entries;

            BucketCapResult cap_result = apply_bucket_caps(partitioned, prev_kept,
                /*max_extruders=*/2, /*min_len_mm=*/12.0, support_layer->support_fills,
                free_extruders, /*min_len_free_mm=*/3.0, free_extruders_exempt,
                chameleon_debug_on ? &chameleon_debug_bucket_entries : nullptr);
            buckets_dropped_min_benefit      += cap_result.buckets_dropped_min_benefit;
            buckets_dropped_min_benefit_free += cap_result.buckets_dropped_min_benefit_free;
            buckets_trimmed_cap              += cap_result.buckets_trimmed_cap;
            buckets_redirected               += cap_result.buckets_redirected;
            buckets_exempt_kept              += cap_result.buckets_exempt_kept;

            if (chameleon_debug_on)
                chameleon_debug_log(chameleon_debug_line +
                    " proj_hits=" + std::to_string(debug_projection_hits) +
                    " proj_misses=" + std::to_string(debug_projection_misses) +
                    " proj_hits_base=" + std::to_string(base_proj_hits_this_layer) +
                    " proj_misses_base=" + std::to_string(base_proj_misses_this_layer) +
                    " buckets=" + chameleon_debug_format_buckets(chameleon_debug_bucket_entries));

            if (!partitioned.empty()) {
                support_layer->interface_by_extruder = std::move(partitioned);
                ++layers_partitioned;
            }
            // else: partitioned can be empty only via (a) an all-degenerate layer (every
            // entity Unchanged under the empty-chain guard) or (b) apply_bucket_caps gating/
            // trimming everything with no-survivor merge-back (support_fills already holds
            // that geometry back). interface_by_extruder stays empty either way, so GCode's
            // dominant-bucket pin has nothing to pin to: the don't-care roles of what is left
            // print in this layer's surface filament rather than the active extruder.
            else if (!support_layer->support_fills.entities.empty())
                support_layer->chameleon_residual_extruder = int(layer_surface_extruder_id);

            // Hysteresis (v2.3 Task 1, spec C2): this layer reached the engine calls, so
            // chameleon_update_prev_kept (BrimFilament.hpp/.cpp - see its own doc
            // comment for the three-way decision) now decides prev_kept/the retention
            // grace instead of the old unconditional overwrite. Only the guards ABOVE
            // this point (plate/visited/zero-sample, all of which `continue` before
            // ever reaching here) leave prev_kept/prev_kept_retained_last_layer
            // unchanged.
            PrevKeptState next_prev_kept_state = chameleon_update_prev_kept(
                { prev_kept, prev_kept_retained_last_layer }, cap_result.kept, had_buckets_pre_gate);
            prev_kept                     = std::move(next_prev_kept_state.prev_kept);
            prev_kept_retained_last_layer = next_prev_kept_state.retained_last_layer;
            // v2.3 Task 3 (spec C5): replace wholesale (not merge) - see
            // descended_last_layer's own declaration comment above for why this layer's
            // fresh accumulation is the whole next-layer state, not an addition to it.
            descended_last_layer = std::move(descended_this_layer);
            support_layer->chameleon_interface_visited = true;
        }

        // Plate layers (the support brim pads under every column of a tree support, the first
        // layer of a normal support). They are never partitioned (plate guard above), and they
        // used to be left to "don't care" - i.e. whatever filament the first layer's tool order
        // happened to start with, often neither the part's nor the support's. Rule: a plate
        // layer prints in the filament the support directly above it prints in - the one with
        // the most extrusion length on the next support layer that prints anything (its matched
        // buckets, plus its leftover support at the filament GCode pins that to). Without one,
        // the surface filament of the plate layer's own object layers. Without a raft this
        // replaces an explicitly configured support/interface filament too (the pads belong to
        // their columns, and matching already decides the columns' colour); with a raft only a
        // don't-care role follows, the raft's base stays in the configured support filament.
        // Re-running is idempotent: the layer above is visited once and keeps its result.
        for (SupportLayer *plate : plate_layers) {
            const SupportLayer *above = nullptr;
            for (const SupportLayer *sl : object->support_layers())
                if (sl != nullptr && sl->print_z > plate->print_z + EPSILON &&
                    (!sl->support_fills.entities.empty() || !sl->interface_by_extruder.empty())) {
                    above = sl;
                    break;
                }
            std::map<unsigned, double> length;
            if (above != nullptr) {
                for (const auto &[extruder, bucket] : above->interface_by_extruder)
                    length[extruder] += total_path_length_mm(bucket);
                if (!above->support_fills.entities.empty()) {
                    int residual = above->chameleon_residual_extruder;
                    if (residual < 0)
                        residual = chameleon_dominant_matched_extruder(above->interface_by_extruder);
                    if (residual >= 0)
                        length[unsigned(residual)] += total_path_length_mm(above->support_fills);
                }
            }
            unsigned winner = 0;
            bool     found  = false;
            double   best   = 0.;
            for (const auto &[extruder, len] : length)
                if (!found || len > best) { // ordered map: a tie keeps the lower id
                    found  = true;
                    best   = len;
                    winner = extruder;
                }
            if (!found)
                winner = layer_surface_extruder(select_layers_overlapping_span(layer_print_zs, plate->print_z - plate->height, plate->print_z,
                                                                               object->layers().front()->print_z - object->layers().front()->height),
                                                {});
            plate->chameleon_residual_extruder  = int(winner);
            plate->chameleon_residual_all_roles = object->config().raft_layers.value == 0;
        }

        // Mixed filaments: every id above comes from a region's filament setting, so a part on a
        // mixed row (a gradient, a ratio mix) yields the row's virtual id - no tool. ToolOrdering
        // scheduled it as a tool and GCode switched to it, indexing per-filament tables past their
        // end (heap corruption, a crash after this pass). Resolve each one to the physical filament
        // a support filament of that id prints with on this layer, merging buckets that meet.
        chameleon_resolve_mixed_support_extruders(print, *object);

        // v2.4 (spec A): "mode=nearest_wall" is now a constant, not a per-object
        // ternary - nearest_wall is the only resolution mode that ever reaches this line
        // (objects with support_filament_matching off `continue`d out above the loop
        // entirely, and nearest_surface no longer exists) - kept as a literal string, not removed,
        // so the line stays a stable grep target and a triage/verify script can still
        // assert "the pass ran for this object" (mode= present) vs. "the object was
        // gated out as manual" (no line at all for that ordinal) - see the legacy-alias
        // verify check (spike/verify_chameleon.sh) for exactly that assertion.
        BOOST_LOG_TRIVIAL(info) << "Chameleon support match: object ordinal " << obj_idx
            << " mode=nearest_wall"
            // v2.3 Task 4 (spec C9): free_set_size is the once-per-PASS
            // layer_filament_table's entry count (z-coincidence rows, not extruders per
            // row) - same value on every object's line since the table is built once
            // before this loop (see chameleon_collect_layer_filaments above). 0 means
            // either mixed-filament gradient was active (table skipped entirely, C1) or
            // no object in the plate has any wall/solid/sparse layer - i.e. the free tier
            // (3mm floor) can never fire this pass; a triage reader can rule the free
            // tier in/out of a gate-count anomaly from this one field before digging into
            // per-layer free_extruders.
            << " free_set_size=" << layer_filament_table.size()
            // v2.4 Task C (spec C): resolved fallback ids, so a triage reader can tell
            // "this object's whole layer degraded to fallback" apart from "the gate
            // dropped a genuinely-matched bucket back to fallback" (same symptom, gcode-
            // side - a run of the fallback color - but different root cause) without
            // re-deriving these from object config by hand.
            << " fallback=" << fallback_extruder
            << " base_fallback=" << base_fallback_extruder
            << " layers_partitioned=" << layers_partitioned
            << " layers_zero_sample=" << layers_zero_sample
            << " buckets_dropped_min_benefit=" << buckets_dropped_min_benefit
            << " buckets_dropped_min_benefit_free=" << buckets_dropped_min_benefit_free
            << " buckets_trimmed_cap=" << buckets_trimmed_cap
            // v2.5a Task 2 (spec item 2): SUBSET of the two counters just above -
            // see buckets_redirected's own declaration comment for the exact
            // relationship.
            << " buckets_redirected=" << buckets_redirected
            << " buckets_exempt_kept=" << buckets_exempt_kept
            << " interface_runs_matched=" << interface_runs_matched
            << " base_runs_matched=" << base_runs_matched
            << " ironing_runs_matched=" << ironing_runs_matched
            // v2.5e/v2.5f: object-wide sums of the per-layer proj_hits/proj_misses debug
            // counts (see the CHAMELEON_DEBUG header comment's proj_hits=/proj_misses=
            // field for the full meaning, incl. the v2.5f note on why this pair is now
            // an ALL-ROLES total) - unlike the other CHAMELEON_DEBUG-only per-layer
            // fields, these are cheap to accumulate unconditionally (interface_proj_
            // hits'/interface_proj_misses'/base_proj_hits'/base_proj_misses' own
            // declaration comments above this loop), so they're meaningful on this
            // BOOST_LOG_TRIVIAL line even when CHAMELEON_DEBUG itself is unset.
            << " interface_proj_hits=" << interface_proj_hits
            << " interface_proj_misses=" << interface_proj_misses
            // v2.5f: base's own isolated share of the totals above (v2.5e review M3
            // fix, base half) - the discriminator this task adds for "is base's new
            // projection branch actually engaging".
            << " base_proj_hits=" << base_proj_hits
            << " base_proj_misses=" << base_proj_misses;

        // CHAMELEON_DEBUG: field-for-field mirror of the BOOST_LOG_TRIVIAL summary line
        // just above, also written to the dedicated debug file - BOOST_LOG_TRIVIAL(info)
        // may be filtered by whatever log severity level is currently configured, and
        // (Part 1's own hard-won lesson, see the CHAMELEON_DEBUG header comment above
        // chameleon_collect_wall_samples) a GUI slicing background thread's
        // BOOST_LOG_TRIVIAL output does not reliably reach the GUI's own log sink at
        // all - so a triage session relying solely on the line above can come up empty
        // even though the pass genuinely ran. "SUMMARY " prefix distinguishes this line
        // from the per-layer lines above it in the same file.
        if (chameleon_debug_on) {
            chameleon_debug_log(
                "SUMMARY obj=" + std::to_string(obj_idx) +
                " mode=nearest_wall" +
                " free_set_size=" + std::to_string(layer_filament_table.size()) +
                " fallback=" + std::to_string(fallback_extruder) +
                " base_fallback=" + std::to_string(base_fallback_extruder) +
                " layers_partitioned=" + std::to_string(layers_partitioned) +
                " layers_zero_sample=" + std::to_string(layers_zero_sample) +
                " buckets_dropped_min_benefit=" + std::to_string(buckets_dropped_min_benefit) +
                " buckets_dropped_min_benefit_free=" + std::to_string(buckets_dropped_min_benefit_free) +
                " buckets_trimmed_cap=" + std::to_string(buckets_trimmed_cap) +
                " buckets_redirected=" + std::to_string(buckets_redirected) +
                " buckets_exempt_kept=" + std::to_string(buckets_exempt_kept) +
                " interface_runs_matched=" + std::to_string(interface_runs_matched) +
                " base_runs_matched=" + std::to_string(base_runs_matched) +
                " ironing_runs_matched=" + std::to_string(ironing_runs_matched) +
                " interface_proj_hits=" + std::to_string(interface_proj_hits) +
                " interface_proj_misses=" + std::to_string(interface_proj_misses) +
                " base_proj_hits=" + std::to_string(base_proj_hits) +
                " base_proj_misses=" + std::to_string(base_proj_misses));
        }
    }
}

// Slicing process, running at a background thread.
void Print::process_perimeters_only(PrintObject &object)
{
    assert(object.print() == this);
    name_tbb_thread_pool_threads_set_locale();
    object.clear_shared_object();
    object.make_perimeters();
}

// Moved here from GCode::_do_export unchanged (per-object prime towers, PR 1): the prime tower step needs the grouping.
void Print::group_print_by_object()
{
    Print     &print           = *this;
    const bool is_bbl_printers = print.is_BBL_printer();
    // Bambu two-extruder printers, print by object: the filament -> nozzle grouping
    // (ToolOrdering::reorder_extruders_for_minimum_flush_volume) never runs for such a plate - it is
    // skipped for a sequential print, and Print::process builds no print-wide ToolOrdering for a
    // by-object plate even with one object - so nothing told the printer which hotend each filament
    // uses: the CONFIG_BLOCK kept the
    // project's stale filament_nozzle_map (an H2D plate with filament_map 2,1,2,2,... went out as
    // "1,0,0,0,..." - filament 5 on nozzle 0, the LEFT hotend, while its AMS feeds the right one),
    // slice_info gave every filament group 0 with no <nozzle> table, and the start G-code's
    // filament_map shim heated and selected the left hotend ("M104 T1 ; rise temp in advance",
    // "G151 P1 M"). Bambu Studio groups print-by-object plates too; group this one from the plate's
    // own map, before the header is written. A by-layer plate keeps the grouping ToolOrdering made.
    // (A by-object plate with ONE object and a prime tower does get the print-wide ToolOrdering, and
    // its grouping, from Print::_make_wipe_tower; keep that one.)
    if (is_bbl_printers && print.config().print_sequence == PrintSequence::ByObject && print.config().nozzle_diameter.size() >= 2 &&
        (print.objects().size() > 1 || !print.has_wipe_tower())) {
        std::vector<std::vector<unsigned int>> layer_filaments;
        for (const PrintObject *object : print.objects()) {
            ToolOrdering object_ordering(*object, (unsigned int) -1);
            for (const LayerTools &lt : object_ordering.layer_tools())
                if (!lt.extruders.empty())
                    layer_filaments.push_back(lt.extruders);
        }
        std::shared_ptr<MultiNozzleUtils::LayeredNozzleGroupResult> grouping;
        if (!layer_filaments.empty()) {
            try {
                grouping = std::make_shared<MultiNozzleUtils::LayeredNozzleGroupResult>(ToolOrdering::group_by_plate_map(&print, layer_filaments));
                if (grouping->get_used_filaments().empty())
                    grouping.reset();
            } catch (const std::exception &e) {
                BOOST_LOG_TRIVIAL(warning) << "print-by-object nozzle grouping failed: " << e.what();
                grouping.reset();
            }
        }
        // As ToolOrdering does for a plate printed by layer. Before the pin rules' map is written below: the plate was cut for
        // the one it had, and a refused plate keeps that one for the next slice.
        if (grouping) {
            if (const std::string mismatch = check_rack_nozzle_diameters(print.config(), *grouping, &print.full_print_config()); !mismatch.empty())
                throw Slic3r::SlicingError(mismatch);
            if (const std::string conflict = print.rack_pin_conflict_error(); !conflict.empty())
                throw Slic3r::SlicingError(conflict);
        }
        // R1 (rack pins, review of PR 1163): on an automatic map the pin rules can move a filament off the plate map's extruder
        // (rack_pin_map; the reach check and the grouping read the same). The moved map is the slice's map: write it
        // where the header, the logical extruders, the temperatures and the start G-code read filament_map, as
        // ToolOrdering::reorder_extruders_for_minimum_flush_volume does for a by-layer plate. Unchanged without pins.
        if (const std::vector<int> moved = print.rack_pin_map(print.filament_map_input());
            moved != print.filament_map_input()) {
            const_cast<PrintConfig &>(print.config()).filament_map.values = moved;
            if (auto *opt = const_cast<DynamicPrintConfig &>(print.full_print_config()).option<ConfigOptionInts>("filament_map", true))
                opt->values = moved;
        }
        // Always replace: a result from an earlier by-layer slice of this Print must not describe this one.
        print.set_nozzle_group_result(grouping);
        if (grouping)
            print.follow_nozzle_flow_types(*grouping);
    } else if (is_bbl_printers && print.config().print_sequence == PrintSequence::ByObject && print.config().nozzle_diameter.size() < 2 &&
               hotend_as_extruder(print.config()) && (print.objects().size() > 1 || !print.has_wipe_tower())) {
        // H3C (one extruder, its rack hotends handled as extruders): the shim above needs two extruders, so a
        // by-object H3C plate had no hotend grouping at all - a one-entry filament_nozzle_map, no pre-heat /
        // pre-cool of the rack hotends (M632 ... W / M104 I.. N0 W / M633, M104 I.. N0 C), every colour change
        // written as a swap in one hotend, while the printer still put the colours in separate hotends (owner's
        // H3C stopped at 97 % on such a plate, 2026-11-23). Group it as Bambu Studio's ByObjectPrintData::build
        // does: the objects' layers in print order, the plate's own grouping mode (as the by-layer pass).
        std::vector<std::vector<unsigned int>> layer_filaments;
        const PrintObject                     *prev_object = nullptr;
        for (const PrintInstance *instance : sort_object_instances_by_model_order(print)) {
            if (instance->print_object == prev_object)
                continue;
            prev_object = instance->print_object;
            ToolOrdering object_ordering(*instance->print_object, (unsigned int) -1);
            for (const LayerTools &lt : object_ordering.layer_tools())
                if (!lt.extruders.empty())
                    layer_filaments.push_back(lt.extruders);
        }
        ToolOrdering::group_print_by_object_hotends(&print, layer_filaments);
    }
}

// The chain GCode::_do_export prints a by-object plate with: the first copy that prints anything prints with
// ToolOrdering(object, -1), whose first filament the start G-code loads; every later copy is chained from the last
// filament of the block before it, and keeps the previous ordering when it is a copy of the same object that starts with that filament. Built after the grouping
// (and its filament_map write), as the export built it. The export reads these orderings (by_object_tool_ordering).
void Print::plan_print_by_object()
{
    m_by_object_plan.clear();
    m_by_object_plan_misses = 0;
    if (m_config.print_sequence != PrintSequence::ByObject)
        return;
    ByObjectPlan &plan          = m_by_object_plan;
    auto          ordering_index = [&plan](const PrintObject &object, unsigned int first_extruder) -> int {
        for (size_t i = 0; i < plan.orderings.size(); ++i)
            if (plan.orderings[i].object == &object && plan.orderings[i].first_extruder == first_extruder)
                return int(i);
        plan.orderings.push_back({ &object, first_extruder, ToolOrdering(object, first_extruder) });
        return int(plan.orderings.size() - 1);
    };

    const std::vector<const PrintInstance *> instances = sort_object_instances_by_model_order(*this);
    // The export's search for the first copy that prints anything (its tool ordering asked for no first filament).
    size_t idx     = 0;
    int    current = -1;
    for (; idx < instances.size(); ++idx) {
        current = ordering_index(*instances[idx]->print_object, (unsigned int) -1);
        if (plan.orderings[size_t(current)].tool_ordering.first_extruder() != (unsigned int) -1)
            break;
    }
    if (idx == instances.size())
        return; // Nothing prints: the export refuses the plate.

    // What every nozzle last held. A nozzle is the filament's in the grouping, else its extruder in filament_map on a
    // printer with several, else the one nozzle.
    const auto   group     = this->get_layered_nozzle_group_result();
    const size_t extruders = m_config.nozzle_diameter.size();
    MultiNozzleUtils::NozzleStatusRecorder status;
    auto load = [&](unsigned int filament) {
        int nozzle = -1, extruder = -1;
        if (group) {
            nozzle   = group->get_nozzle_id(int(filament), -1);
            extruder = group->get_extruder_id(int(filament), -1);
        }
        if (nozzle < 0) {
            const std::vector<int> &fm = m_config.filament_map.values;
            extruder = extruders >= 2 ? (filament < fm.size() && fm[filament] >= 1 ? fm[filament] - 1 : -1) : 0;
            nozzle   = extruder;
        }
        if (nozzle < 0)
            return;
        status.set_nozzle_status(nozzle, int(filament), extruder);
        status.set_current_extruder_id(extruder);
    };

    unsigned int       final_extruder = plan.orderings[size_t(current)].tool_ordering.last_extruder();
    const PrintObject *prev_object    = instances[idx]->print_object;
    // The filament the start G-code loads: the first copy's ToolOrdering(object, -1) starts with it.
    const unsigned int start_extruder = plan.orderings[size_t(current)].tool_ordering.first_extruder();
    for (; idx < instances.size(); ++idx) {
        const PrintObject &object = *instances[idx]->print_object;
        ByObjectBlock      block;
        block.instance             = instances[idx];
        block.nozzle_status_before = status;
        if (!plan.blocks.empty() &&
            (&object != prev_object || plan.orderings[size_t(current)].tool_ordering.first_extruder() != final_extruder)) {
            block.rebuilt      = true;
            block.chained_from = final_extruder;
            current            = ordering_index(object, final_extruder);
            const ToolOrdering &rebuilt = plan.orderings[size_t(current)].tool_ordering;
            if (rebuilt.first_extruder() == (unsigned int) -1) {
                // The export skips this copy (and keeps the previous object as the one printed last).
                plan.blocks.push_back(std::move(block));
                continue;
            }
            final_extruder = rebuilt.last_extruder();
        }
        const ToolOrdering &ordering = plan.orderings[size_t(current)].tool_ordering;
        block.ordering               = current;
        block.first_extruder         = ordering.first_extruder();
        block.last_extruder          = ordering.last_extruder();
        // Later blocks start after the export's block-entry change to their first filament.
        block.loaded_extruder        = plan.blocks.empty() ? start_extruder : block.first_extruder;
        for (const LayerTools &lt : ordering)
            for (unsigned int filament : lt.extruders)
                load(filament);
        plan.blocks.push_back(std::move(block));
        prev_object = &object;
    }
    plan.nozzle_status_after = status;
}

ToolOrdering Print::by_object_tool_ordering(const PrintObject &object, unsigned int first_extruder) const
{
    if (const ToolOrdering *stored = m_by_object_plan.find(&object, first_extruder))
        return *stored;
    ++m_by_object_plan_misses;
    BOOST_LOG_TRIVIAL(warning) << "print by object: no planned tool ordering for object " << object.model_object()->name
                               << " starting with filament " << int(first_extruder) << "; building it at export";
    return ToolOrdering(object, first_extruder);
}

// Shared tool pass (mixed_layering_shared_pass on): the groups planned and whether the G-code prints them, for gate logs.
static void log_shared_pass(const MixedLayeringSharedPlan &plan)
{
    if (! plan.requested)
        return;
    BOOST_LOG_TRIVIAL(warning) << boost::format("Mixed layer heights, shared tool pass (%1%%2%): %3% printed layers -> %4% "
                                                "groups, %5% of more than one layer (%6% layers, widest %7% mm); tool changes %8% -> %9% "
                                                "by the model, %10% -> %11% built%12%") %
                                      (plan.applied ? "printed" : "not printed") % (plan.without_tower ? ", no prime tower" : "") %
                                      plan.layers % plan.groups % plan.shared_groups % plan.shared_layers % plan.widest %
                                      plan.model.without % plan.model.with % plan.without % plan.with %
                                      (plan.refused.empty() ? std::string() : "; refused: " + plan.refused);
}

// Shared tool pass S3: the slicing note's sentence for a plate whose layers print grouped.
static std::string shared_pass_note(const MixedLayeringSharedPlan &plan)
{
    // TRN %1%: object layers printed together with another object's layer; %2%: all object layers of the plate. %3% and
    // %4%: numbers of tool changes.
    return (boost::format(L("The objects have different layer heights. Where their layers are less than the finest layer height apart, "
                            "they print in one pass per filament and share their tool changes: %1% of %2% layers share, and "
                            "the plate makes %3% tool changes instead of %4%.")) %
            plan.shared_layers % plan.layers % plan.with % plan.without)
        .str();
}

// Resin wells: areas that don't work are left out with a line per object. Only a plate that asks for wells and gets none at all stops.
void Print::check_resin_wells() const
{
    const PrintObject *asked = nullptr;
    for (const PrintObject *object : m_objects) {
        const ResinWellsSummary &wells = object->resin_wells();
        if (!wells.enabled)
            continue;
        if (wells.vase || wells.made > 0)
            return;
        if (asked == nullptr)
            asked = object;
    }
    if (asked == nullptr)
        return;
    const std::string reasons = asked->resin_wells().reasons();
    throw SlicingError(reasons.empty() ?
                           _u8L("No resin well could be made on this plate: there is no flat top or recess for the chosen Resin wells mode. "
                                "Choose another mode, or set Resin wells to Off.") :
                           // TRN %1% lists the areas left out, e.g. "2 too narrow, 1 sloped top".
                           Slic3r::format(_u8L("No resin well could be made on this plate (%1%). Choose another mode, or set Resin wells to Off."), reasons),
                       asked->id().id);
}

void Print::process(long long *time_cost_with_cache, bool use_cache)
{
    long long start_time = 0, end_time = 0;
    if (time_cost_with_cache)
        *time_cost_with_cache = 0;

    // Slicing pipeline plugins: this run's copy of the dispatcher, active only when the print
    // names a pipeline plugin. Without one every hook below is skipped and the slice is unchanged.
    m_pipeline_hook = slicing_pipeline_hook_fn();
    {
        const auto* sp = this->config().option<ConfigOptionStrings>("slicing_pipeline_plugin");
        m_pipeline_plugin_active = m_pipeline_hook && sp && !sp->values.empty();
    }

    name_tbb_thread_pool_threads_set_locale();

    //compute the PrintObject with the same geometries
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": this=%1%, enter, use_cache=%2%, object size=%3%")%this%use_cache%m_objects.size();
    // Print by object: the plan of an earlier run may name objects apply() has deleted since; rebuilt below.
    m_by_object_plan.clear();
    // Low RAM mode: a released print slices again from scratch (all its steps are undone); the layers come back.
    m_slice_data_released = false;
    for (PrintObject *obj : m_objects)
        obj->m_released_first_layer = PrintObject::ReleasedFirstLayer();
    if (m_objects.empty())
        return;

    EDGE_LIFECYCLE_FIRE(LifecycleEvent::SliceStarted,
        ctx.id                 = std::to_string(m_model.id().id);
        ctx.name               = get_model_name();
        ctx.code               = LifecycleEvtCode::Ok;
        ctx.cancellation_check = [this]() { return canceled(); };);

    for (PrintObject *obj : m_objects)
        obj->clear_shared_object();

    //add the print_object share check logic
    auto is_print_object_the_same = [this](const PrintObject* object1, const PrintObject* object2) -> bool{
        if (object1->trafo().matrix() != object2->trafo().matrix())
            return false;
        // Layers are stored relative to center_offset(), which comes from the first instance of each ModelObject, so it
        // can differ between objects with the same trafo. Sharing the layers would then print the object in the wrong place.
        if (object1->center_offset() != object2->center_offset())
            return false;
        const ModelObject* model_obj1 = object1->model_object();
        const ModelObject* model_obj2 = object2->model_object();
        if (model_obj1->volumes.size() != model_obj2->volumes.size())
            return false;
        bool has_extruder1 = model_obj1->config.has("extruder");
        bool has_extruder2 = model_obj2->config.has("extruder");
        if ((has_extruder1 != has_extruder2)
            || (has_extruder1 && model_obj1->config.extruder() != model_obj2->config.extruder()))
            return false;
        for (int index = 0; index < model_obj1->volumes.size(); index++) {
            const ModelVolume &model_volume1 = *model_obj1->volumes[index];
            const ModelVolume &model_volume2 = *model_obj2->volumes[index];
            if (model_volume1.type() != model_volume2.type())
                return false;
            if (model_volume1.mesh_ptr() != model_volume2.mesh_ptr())
                return false;
            if (!(model_volume1.get_transformation() == model_volume2.get_transformation()))
                return false;
            has_extruder1 = model_volume1.config.has("extruder");
            has_extruder2 = model_volume2.config.has("extruder");
            if ((has_extruder1 != has_extruder2)
                || (has_extruder1 && model_volume1.config.extruder() != model_volume2.config.extruder()))
                return false;
            if (!model_volume1.supported_facets.equals(model_volume2.supported_facets))
                return false;
            if (!model_volume1.seam_facets.equals(model_volume2.seam_facets))
                return false;
            if (!model_volume1.mmu_segmentation_facets.equals(model_volume2.mmu_segmentation_facets))
                return false;
            if (!model_volume1.fuzzy_skin_facets.equals(model_volume2.fuzzy_skin_facets))
                return false;
            if (!model_volume1.inset_facets.equals(model_volume2.inset_facets))
                return false;
            if (!model_volume1.open_top_facets.equals(model_volume2.open_top_facets))
                return false;
            if (model_volume1.config.get() != model_volume2.config.get())
                return false;
        }
        //if (!object1->config().equals(object2->config()))
        //    return false;
        if (model_obj1->config.get() != model_obj2->config.get())
            return false;
        // Height range modifiers give the layers in their range other regions, so an object whose ranges differ
        // cannot take over the other object's layers (OrcaSlicer #17279).
        const t_layer_config_ranges &ranges1 = model_obj1->layer_config_ranges;
        const t_layer_config_ranges &ranges2 = model_obj2->layer_config_ranges;
        if (ranges1.size() != ranges2.size()
            || !std::equal(ranges1.begin(), ranges1.end(), ranges2.begin(), [](const auto &range1, const auto &range2) {
                   return range1.first == range2.first && range1.second.get() == range2.second.get();
               }))
            return false;
        return true;
    };
    int object_count = m_objects.size();
    std::set<PrintObject*> need_slicing_objects;
    std::set<PrintObject*> re_slicing_objects;
    if (!use_cache) {
        for (int index = 0; index < object_count; index++)
        {
            PrintObject *obj =  m_objects[index];
            for (PrintObject *slicing_obj : need_slicing_objects)
            {
                if (is_print_object_the_same(obj, slicing_obj)) {
                    obj->set_shared_object(slicing_obj);
                    break;
                }
            }
            if (!obj->get_shared_object())
                need_slicing_objects.insert(obj);
        }
    }
    else {
        for (int index = 0; index < object_count; index++)
        {
            PrintObject *obj =  m_objects[index];
            if (obj->layer_count() > 0)
                need_slicing_objects.insert(obj);
        }
        for (int index = 0; index < object_count; index++)
        {
            PrintObject *obj =  m_objects[index];
            bool found_shared = false;
            if (need_slicing_objects.find(obj) == need_slicing_objects.end()) {
                for (PrintObject *slicing_obj : need_slicing_objects)
                {
                    if (is_print_object_the_same(obj, slicing_obj)) {
                        obj->set_shared_object(slicing_obj);
                        found_shared = true;
                        break;
                    }
                }
                if (!found_shared) {
                    BOOST_LOG_TRIVIAL(warning) << boost::format("Also can not find the shared object, identify_id %1%, maybe shared object is skipped")%obj->model_object()->instances[0]->loaded_id;
                    //throw Slic3r::SlicingError("Cannot find the cached data.");
                    //don't report errot, set use_cache to false, and reslice these objects
                    need_slicing_objects.insert(obj);
                    re_slicing_objects.insert(obj);
                    //use_cache = false;
                }
            }
        }
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": total object counts %1% in current print, need to slice %2%")%m_objects.size()%need_slicing_objects.size();
    BOOST_LOG_TRIVIAL(info) << "Starting the slicing process." << log_memory_info();

    // OrcaSlicer #17335: runs a step on the objects `needs` selects and `skip` on the others. A step of an object reads
    // that object and the print's configuration only, which the support step has always relied on, so the objects run
    // the step together: one after another, each object's serial parts and slowest layers kept most of the cores idle.
    // Each object's step runs isolated in the TBB arena; the first failing object's error is rethrown, as before.
    // Nothing enforces that rule. In particular, the PrintObjects made from one ModelObject, one per distinct instance
    // transformation, share its ModelVolumes, whose lazily filled caches are not all guarded: a step must not fill them
    // (ModelVolume::is_splittable() and get_extruders() are the exceptions, under a lock; ModelObject::min_z() and max_z()
    // are filled below, before the steps).
    // EdgeSlicer keeps the objects in m_objects order, one after another, as before:
    // - with a slicing pipeline plugin active: its hooks run between the objects;
    // - in Low RAM mode: objects slicing at the same time would hold their working data at the same time;
    // - on a plate printed through several nozzle diameters: the plate's bed slab plan (AdaptiveLayerMerge) and the
    //   support merge plan read other objects' first layers and plate-wide state while the objects slice.
    const bool objects_in_order = m_pipeline_plugin_active || low_memory_mode() || this->uses_multiple_nozzle_diameters();
    BOOST_LOG_TRIVIAL(info) << "Slicing steps run " << (objects_in_order ? "object by object" : "on the objects together");
    auto for_each_object_step = [this, objects_in_order](auto &&needs, auto &&process, auto &&skip) {
        if (objects_in_order) {
            for (PrintObject *obj : m_objects)
                if (needs(obj))
                    process(obj);
                else
                    skip(obj);
            return;
        }
        std::vector<PrintObject*> objects;
        for (PrintObject *obj : m_objects)
            if (needs(obj))
                objects.push_back(obj);
        if (objects.size() == 1)
            process(objects.front());
        else if (objects.size() > 1)
            parallel_for_first_error(objects.size(), 1, [&process, &objects](size_t i) { process(objects[i]); });
        // EdgeSlicer: the objects that take another object's layers are marked after the others ran the step, not
        // before (as upstream does): the infill step warns from the first layer of the object they share.
        for (PrintObject *obj : m_objects)
            if (! needs(obj))
                skip(obj);
    };
    if (! objects_in_order)
        // Filled lazily and unguarded; the objects of one ModelObject would fill them at once (Auto-Drop's floating gap).
        for (PrintObject *obj : m_objects)
            if (! obj->model_object()->instances.empty()) {
                obj->model_object()->min_z();
                obj->model_object()->max_z();
            }

    if (!use_cache) {
        // Fire the SlicingPipeline hook for `obj` iff it just (re)computed `pstep` this pass.
        auto hook_after = [this](PrintObject* obj, bool was_done, PrintObjectStep pstep, SlicingPipelineStepPlugin sstep) {
            if (m_pipeline_plugin_active && !was_done && obj->is_step_done(pstep))
                run_pipeline_hook(sstep, obj);
        };

        // Mixed first slab, re-review R2: one ladder per nozzle for the whole plate. Slice every object first and ask each
        // which nozzles it gives a bed slab, so every object plans its walls and support above the same slab. An object
        // whose ladders were planned with another set plans again. Plates with one nozzle size skip all of this.
        m_plate_bed_slab_nozzles.clear();
        if (! m_pipeline_plugin_active && this->uses_multiple_nozzle_diameters()) {
            for (PrintObject *obj : m_objects)
                if (need_slicing_objects.count(obj) != 0)
                    obj->slice();
            for (PrintObject *obj : m_objects) {
                if (! obj->is_step_done(posSlice))
                    continue;
                std::vector<double> nozzles;
                obj->compute_adaptive_merge_groups(&nozzles);
                for (double nozzle : nozzles)
                    if (! this->plate_nozzle_has_bed_slab(nozzle))
                        m_plate_bed_slab_nozzles.emplace_back(nozzle);
            }
            std::sort(m_plate_bed_slab_nozzles.begin(), m_plate_bed_slab_nozzles.end());
            for (PrintObject *obj : m_objects)
                if (need_slicing_objects.count(obj) != 0 && obj->is_step_done(posPerimeters) &&
                    obj->m_plate_bed_slab_nozzles_used != m_plate_bed_slab_nozzles)
                    for (PrintObjectStep step : { posPerimeters, posPrepareInfill, posInfill, posIroning, posContouring, posSupportMaterial,
                                                  posSimplifyPath, posSimplifyInfill, posSimplifySupportPath })
                        obj->invalidate_step_from_worker(step);
            for (PrintObject *obj : m_objects)
                // Its line about the "No top layers" paint is counted from the infill and the supports.
                if (obj->model_object()->is_open_top_painted() && ! obj->is_step_done(posPrepareInfill))
                    obj->invalidate_step_from_worker(posDetectOverhangsForLift);
        }

        auto needs_slicing = [&need_slicing_objects](PrintObject *obj) { return need_slicing_objects.count(obj) != 0; };
        for_each_object_step(needs_slicing, [&](PrintObject *obj) {
                if (m_pipeline_plugin_active) {
                    // Slice on its own first so the Slice boundary is hookable before the perimeters.
                    // Same object order as without a plugin: this object's slices, then its perimeters.
                    const bool slice_was_done = obj->is_step_done(posSlice);
                    obj->slice();
                    hook_after(obj, slice_was_done, posSlice, SlicingPipelineStepPlugin::posSlice);
                    // Re-snapshot each layer's raw_slices AFTER the Slice hook ran, so the
                    // plugin's mutation becomes the untyped baseline.
                    if (!slice_was_done && obj->is_step_done(posSlice))
                        for (Layer *layer : obj->layers())
                            layer->backup_untyped_slices();
                }
                const bool was_done = obj->is_step_done(posPerimeters);
                obj->make_perimeters();   // slices first unless posSlice is already done
                hook_after(obj, was_done, posPerimeters, SlicingPipelineStepPlugin::posPerimeters);
            }, [](PrintObject *obj) {
                if (obj->set_started(posSlice)) {
                    // The wells and the painted insets came with the layers.
                    if (const PrintObject *src = obj->get_shared_object()) {
                        obj->m_resin_wells        = src->m_resin_wells;
                        obj->m_painted_insets     = src->m_painted_insets;
                        obj->m_inset_paint_counts = src->m_inset_paint_counts;
                    }
                    obj->set_done(posSlice);
                }
                if (obj->set_started(posPerimeters))
                    obj->set_done(posPerimeters);
            });
        this->check_painted_insets();
        this->check_resin_wells();
        for_each_object_step(needs_slicing, [&](PrintObject *obj) {
                const bool was_done = obj->is_step_done(posEstimateCurledExtrusions);
                obj->estimate_curled_extrusions();
                hook_after(obj, was_done, posEstimateCurledExtrusions, SlicingPipelineStepPlugin::posEstimateCurledExtrusions);
            }, [](PrintObject *obj) {
                if (obj->set_started(posEstimateCurledExtrusions)) {
                    obj->warn_painted_insets();
                    obj->warn_resin_wells();
                    obj->set_done(posEstimateCurledExtrusions);
                }
            });
        for_each_object_step(needs_slicing, [&](PrintObject *obj) {
                if (m_pipeline_plugin_active) {
                    // infill() prepares first; run that step on its own so its boundary is hookable.
                    const bool prepare_was_done = obj->is_step_done(posPrepareInfill);
                    obj->prepare_infill();
                    hook_after(obj, prepare_was_done, posPrepareInfill, SlicingPipelineStepPlugin::posPrepareInfill);
                }
                const bool was_done = obj->is_step_done(posInfill);
                obj->infill();
                hook_after(obj, was_done, posInfill, SlicingPipelineStepPlugin::posInfill);
            }, [](PrintObject *obj) {
                if (obj->set_started(posPrepareInfill))
                    obj->set_done(posPrepareInfill);
                if (obj->set_started(posInfill)) {
                    // A sharing object follows its source in m_objects, and for_each_object_step() marks it after
                    // the objects that ran the step, so the source's first layer is filled by now; warn on this
                    // copy too, by its own name.
                    if (const PrintObject *src = obj->get_shared_object())
                        obj->warn_if_first_layer_prints_nothing(*src);
                    obj->set_done(posInfill);
                }
            });
        for_each_object_step(needs_slicing, [&](PrintObject *obj) {
                const bool was_done = obj->is_step_done(posIroning);
                obj->ironing();
                hook_after(obj, was_done, posIroning, SlicingPipelineStepPlugin::posIroning);
            }, [](PrintObject *obj) {
                if (obj->set_started(posIroning))
                    obj->set_done(posIroning);
            });

        // ZAA (Z contouring): after infill and ironing, before path simplification. OrcaSlicer #17335 keeps Z contouring
        // object by object, and so does EdgeSlicer (curved tops share this step).
        // EdgeSlicer, curved tops (P2): an object with curved tops on runs this step after its supports
        // (below), so the curved block is checked against the final support layers.
        for (PrintObject *obj : m_objects) {
            if (need_slicing_objects.count(obj) != 0) {
                if (! obj->curved_tops_after_support()) {
                    const bool was_done = obj->is_step_done(posContouring);
                    obj->contour_z();
                    hook_after(obj, was_done, posContouring, SlicingPipelineStepPlugin::posContouring);
                }
            }
            else {
                if (obj->set_started(posContouring))
                    obj->set_done(posContouring);
            }
        }

        // Which objects had their supports before this pass, so the hook fires only for fresh ones.
        // Captured before the support loop; the hook runs after it (never inside the TBB loop).
        std::vector<char> sup_was_done(m_objects.size(), 1);
        if (m_pipeline_plugin_active)
            for (size_t i = 0; i < m_objects.size(); ++i)
                sup_was_done[i] = m_objects[i]->is_step_done(posSupportMaterial) ? 1 : 0;

        tbb::parallel_for(tbb::blocked_range<int>(0, int(m_objects.size())),
            [this, need_slicing_objects](const tbb::blocked_range<int>& range) {
                for (int i = range.begin(); i < range.end(); i++) {
                    PrintObject* obj = m_objects[i];
                    if (need_slicing_objects.count(obj) != 0) {
                        obj->generate_support_material();
                    }
                    else {
                        if (obj->set_started(posSupportMaterial))
                            obj->set_done(posSupportMaterial);
                    }
                }
            }
        );

        if (m_pipeline_plugin_active)
            for (size_t i = 0; i < m_objects.size(); ++i)
                if (need_slicing_objects.count(m_objects[i]) != 0 && !sup_was_done[i]
                    && m_objects[i]->is_step_done(posSupportMaterial))
                    run_pipeline_hook(SlicingPipelineStepPlugin::posSupportMaterial, m_objects[i]);

        // Curved tops: contouring of these objects completes here, after their supports, so their
        // Contouring hook fires here too (and after their SupportMaterial hook).
        for (PrintObject *obj : m_objects)
            if (need_slicing_objects.count(obj) != 0 && obj->curved_tops_after_support()) {
                const bool was_done = obj->is_step_done(posContouring);
                obj->contour_z();
                hook_after(obj, was_done, posContouring, SlicingPipelineStepPlugin::posContouring);
            }

        for_each_object_step(needs_slicing, [&](PrintObject *obj) {
                const bool was_done = obj->is_step_done(posDetectOverhangsForLift);
                obj->detect_overhangs_for_lift();
                hook_after(obj, was_done, posDetectOverhangsForLift, SlicingPipelineStepPlugin::posDetectOverhangsForLift);
            }, [](PrintObject *obj) {
                if (obj->set_started(posDetectOverhangsForLift)) {
                    // Counted on the object whose layers this one shares.
                    if (const PrintObject *src = obj->get_shared_object()) {
                        obj->m_no_top_layers = src->m_no_top_layers;
                        obj->m_open_top_areas.clear();
                    }
                    obj->warn_no_top_layers();
                    obj->set_done(posDetectOverhangsForLift);
                }
            });
    }
    else {
        for (PrintObject *obj : m_objects) {
            if (re_slicing_objects.count(obj) == 0) {
                if (obj->set_started(posSlice))
                    obj->set_done(posSlice);
                if (obj->set_started(posPerimeters))
                    obj->set_done(posPerimeters);
                if (obj->set_started(posPrepareInfill))
                    obj->set_done(posPrepareInfill);
                if (obj->set_started(posInfill))
                    obj->set_done(posInfill);
                if (obj->set_started(posIroning))
                    obj->set_done(posIroning);
                if (obj->set_started(posContouring))
                    obj->set_done(posContouring);
                if (obj->set_started(posSupportMaterial))
                    obj->set_done(posSupportMaterial);
                if (obj->set_started(posDetectOverhangsForLift))
                    obj->set_done(posDetectOverhangsForLift);
            }
            else {
                obj->make_perimeters();
                obj->infill();
                obj->ironing();
                // Curved tops (P2): after the supports, as above.
                if (obj->curved_tops_after_support()) {
                    obj->generate_support_material();
                    obj->contour_z();
                } else {
                    obj->contour_z();
                    obj->generate_support_material();
                }
                obj->detect_overhangs_for_lift();
                obj->estimate_curled_extrusions();
            }
        }
    }

    for (PrintObject *obj : m_objects)
    {
        if (need_slicing_objects.count(obj) == 0) {
            obj->copy_layers_from_shared_object();
            obj->copy_layers_overhang_from_shared_object();
        }
    }

    // Chameleon P2: assign support-interface extruders by nearest wall BEFORE ToolOrdering
    // is built below - every object's support material (generate_support_material, above,
    // fresh or copied from a shared object) has finished, and the per-support-layer block
    // in ToolOrdering.cpp reads SupportLayer::interface_by_extruder at ctor time, so it
    // must already be populated by the time psWipeTower constructs the tool ordering.
    chameleon_assign_support_interfaces(*this);

    // Dual-nozzle (H2D / H2C / X2D): tell the filament grouping which filaments each nozzle cannot reach
    // (something it prints lies in the strip only the other nozzle reaches, or above its own height limit),
    // so an automatic grouping never assigns a filament to a nozzle that would have to leave its reach.
    // Cheap no-op (empty sets) for single-nozzle machines and the U1, which declare no extruder areas.
    std::vector<std::set<int>> unprintable_filaments;
    {
        std::vector<std::set<int>> geometric_unprintables(m_config.nozzle_diameter.size());
        for (PrintObject *obj : m_objects) {
            const std::vector<std::set<int>> object_unprintables = obj->detect_extruder_geometric_unprintables();
            for (size_t idx = 0; idx < object_unprintables.size() && idx < geometric_unprintables.size(); ++idx)
                geometric_unprintables[idx].insert(object_unprintables[idx].begin(), object_unprintables[idx].end());
        }
        // The prime tower is printed on by every filament, so a nozzle that cannot reach the tower cannot print
        // any of them. Telling the grouping keeps an automatic grouping off that nozzle (a project whose
        // tower sits in a strip only one nozzle reaches would otherwise be grouped onto the other one). When
        // no nozzle reaches the tower there is nothing to steer towards, and the warning/error says so.
        // Always from the estimate, also when the tower is made already: a plate that is sliced again must be grouped
        // as a fresh slice of it, which knows no more than that. The map as it was asked for, also when it is shorter than
        // the filament list: filament_map_input() gives the computed one then.
        const std::vector<bool> reaches = this->prime_tower_reach(&m_filament_map_input);
        for (size_t e = 0; e < reaches.size() && e < geometric_unprintables.size(); ++e)
            if (!reaches[e])
                for (unsigned int f : this->extruders(true))
                    geometric_unprintables[e].insert(int(f));
        if (const FilamentMapMode mode = m_config.filament_map_mode.value;
            mode != FilamentMapMode::fmmManual && mode != FilamentMapMode::fmmNozzleManual && !this->filament_map_decided())
            unprintable_filaments = geometric_unprintables;
        add_support_geometric_unprintables(*this, geometric_unprintables);
        this->set_geometric_unprintable_filaments(geometric_unprintables);
    }

    // A moved copy or a moved prime tower leaves the tower step done. When other nozzles reach the tower, or the copy's
    // walls, its support or the parts it takes flushes into now, the grouping and the tool ordering were planned with the
    // wrong reach: take the step back.
    if (std::vector<unsigned int> reach = tool_ordering_reach(*this);
        reach != m_tool_ordering_reach || unprintable_filaments != m_planned_unprintable_filaments) {
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        this->invalidate_steps_without_cancel({ psWipeTower, psSkirtBrim, psConflictCheck });
        m_tool_ordering_reach           = std::move(reach);
        m_planned_unprintable_filaments = std::move(unprintable_filaments);
    }
    // Tools primed in the model: what they prime in also follows settings that only the export reads otherwise.
    if (prime_into_model_signature(*this) != m_prime_into_model_signature) {
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        this->invalidate_steps_without_cancel({ psWipeTower, psSkirtBrim, psConflictCheck });
    }

    // Print by object: group the filaments onto the nozzles and plan every copy's chained tool ordering before the
    // prime tower step, which the per-object prime towers will plan from it. On every call, as GCode::_do_export
    // grouped on every export: moving a copy changes the print order but leaves psWipeTower done.
    this->group_print_by_object();
    this->plan_print_by_object();
    if (m_config.print_sequence.value == PrintSequence::ByObject && !this->has_wipe_tower())
        // The prime tower per object is made with the filaments' temperatures. By layer the tool ordering is still to come.
        this->resolve_printed_temperature_deltas();
    // A moved copy leaves the tower step done, and with it the automatic filament map. When its brim is within reach of
    // other nozzles now, make both again: the map was steered by the brims as they were.
    if (m_brim_reach_demands && this->is_step_done(psWipeTower) && !m_tool_ordering.empty() &&
        brim_reach_demands(*this, m_tool_ordering.front()) != *m_brim_reach_demands) {
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        this->invalidate_steps_without_cancel({ psWipeTower, psSkirtBrim, psConflictCheck });
    }
    // Per-object prime towers are planned from that plan. A change of the clearance settings re-orders the blocks and may
    // move the towers but only invalidates the G-code: the skirt step below makes them again, and then lays the skirt and
    // the brims for them.
    if (this->object_tower_mode() && this->is_step_done(psWipeTower) && this->is_step_done(psSkirtBrim) &&
        this->object_towers_signature() != m_object_towers_signature) {
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        this->invalidate_steps_without_cancel({ psSkirtBrim, psConflictCheck });
    }

    if (this->set_started(psWipeTower)) {
        m_wipe_tower_data.clear();
        m_tool_ordering.clear();
        m_brim_reach_demands.reset();
        m_prime_into_model_signature = prime_into_model_signature(*this);
        // Orca: _make_wipe_tower() sets it up only for a tower it generates, so none is left from an earlier
        // slicing of the plate, nor uninitialized when the plate turns out to change no filament.
        m_fake_wipe_tower = FakeWipeTower();
        // Per-object prime towers (none, and no notice, unless prime_tower_per_object is on).
        this->make_object_wipe_towers();
        if (this->has_wipe_tower()) {
            this->_make_wipe_tower(m_wipe_tower_data, m_fake_wipe_tower, nullptr, this->plate_wipe_tower_position());
            // By object (one object), the filaments were grouped only now, after the plan above. Which filament prints
            // support, or takes a flush, that not every nozzle reaches follows the map, so plan again.
            if (m_config.print_sequence == PrintSequence::ByObject && ! m_tool_ordering_reach.empty())
                this->plan_print_by_object();
            this->warn_if_tower_flush_large();
            this->warn_mixed_layering();
        } else if (this->config().print_sequence != PrintSequence::ByObject) {
        	// Initialize the tool ordering, so it could be used by the G-code preview slider for planning tool changes and filament switches.
            // Shared tool pass S3 (owner D5): the export prints this ordering, grouped when that saves tool changes.
        	m_tool_ordering = ToolOrdering(*this, -1, false, true);
            if (m_tool_ordering.empty() || m_tool_ordering.last_extruder() == unsigned(-1))
                throw Slic3r::SlicingError("The print is empty. The model is not printable with current print settings.");
            // A tool changer without a tower: which infill and support its tools prime in.
            plan_prime_into_model(*this, m_tool_ordering);
            if (const MixedLayeringSharedPlan &plan = m_tool_ordering.shared_pass(); plan.watches_positions) {
                log_shared_pass(plan);
                if (plan.applied)
                    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, shared_pass_note(plan),
                                                  PrintStateBase::SlicingMixedLayeringToolChanges);
            }
        }
        this->set_done(psWipeTower);
        if (m_pipeline_plugin_active) run_pipeline_hook(SlicingPipelineStepPlugin::psWipeTower, nullptr);
        // The skirt goes around the tower just made and the object brims leave room for it; whether the skirt is laid per
        // object follows the filament map (_make_skirt).
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        this->invalidate_steps_without_cancel({ psSkirtBrim });
    }
    // Again with the tool ordering just made.
    this->resolve_printed_temperature_deltas();
    if (this->has_wipe_tower()) {
        // The tower may have moved since it was made: its stand-in, which the object brims below and the conflict check
        // read, moves along.
        m_fake_wipe_tower.set_pos_and_rotation(this->plate_wipe_tower_position().cast<float>(), float(m_config.wipe_tower_rotation_angle.value));
        // Validated on every process() run rather than only when the wipe tower step is (re)generated.
        // Moving the tower changes only wipe_tower_x/y, which invalidates psSkirtBrim but not psWipeTower,
        // so a validate call living inside _make_wipe_tower would be skipped and keep using the stale
        // position, missing a fresh collision. The tower geometry (tool_changes) is stored in the local
        // frame and is position independent, so re-checking here with the current position is correct.
        this->validate_compacted_wipe_tower_clearance();
        // N2: the drop decision is not baked into the tower step. Instance drag only
        // invalidates skirt/brim + G-code; wipe_tower_x/y/rotation only skirt/brim;
        // clearance keys only G-code. Re-pick here with current positions so preview
        // and a later export see the same fresh flag / TCR.
        this->select_final_purge_variant();
        // The grouping has run: whatever nozzle each filament ended up on must reach the tower.
        const std::string reach_error = prime_tower_reach_error(*this, true);
        if (!reach_error.empty())
            throw Slic3r::SlicingError(reach_error);
    }
    if (this->set_started(psSkirtBrim)) {
        this->set_status(70, L("Generating skirt & brim"));
        // Per-object prime towers stand beside their copies and print in their blocks, so they follow a copy that moved
        // or a print order that changed. Neither invalidates psWipeTower, but both re-run this step: generate them again
        // here when what they were made from changed.
        if (this->object_tower_mode() && this->object_towers_signature() != m_object_towers_signature)
            this->make_object_wipe_towers();

        if (time_cost_with_cache)
            start_time = (long long)Slic3r::Utils::get_current_time_utc();

        m_skirt.clear();
        m_skirt_brim_groups.clear();
        m_has_shared_per_object_skirt = false;
        m_skirt_convex_hull.clear();
        m_objectBrimAreasByInstance.clear();
        m_first_layer_convex_hull.points.clear();
        for (PrintObject *object : m_objects)  object->m_skirt.clear();

        //BBS: get the objects' indices when GCodes are generated
        ToolOrdering tool_ordering;
        unsigned int initial_extruder_id = (unsigned int)-1;
        bool         has_wipe_tower = false;
        std::vector<const PrintInstance*> 					print_object_instances_ordering;
        std::vector<const PrintInstance*>::const_iterator 	print_object_instance_sequential_active;
        std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> layers_to_print = GCode::collect_layers_to_print(*this);
        std::vector<unsigned int> printExtruders;
        if (this->config().print_sequence == PrintSequence::ByObject) {
            // Order object instances for sequential print.
            print_object_instances_ordering = sort_object_instances_by_model_order(*this);
            //        print_object_instances_ordering = sort_object_instances_by_max_z(print);
            print_object_instance_sequential_active = print_object_instances_ordering.begin();
            std::vector<unsigned int> first_layer_used_filaments;
            std::vector<unsigned int> used_filaments;
            for (; print_object_instance_sequential_active != print_object_instances_ordering.end(); ++print_object_instance_sequential_active) {
                tool_ordering = ToolOrdering(*(*print_object_instance_sequential_active)->print_object, initial_extruder_id);
                if (!tool_ordering.empty())
                    append(first_layer_used_filaments, tool_ordering.front().extruders);
                append(used_filaments, tool_ordering.all_extruders());
                if ((initial_extruder_id = tool_ordering.first_extruder()) != static_cast<unsigned int>(-1)) {
                    append(printExtruders, tool_ordering.tools_for_layer(layers_to_print.front().first).extruders);
                }
            }
            // A mixed (virtual) slot only reaches the nozzle as its physical components.
            const size_t num_physical = m_config.filament_diameter.size();
            m_mixed_filament_mgr.expand_0based_extruder_ids(first_layer_used_filaments, num_physical);
            m_mixed_filament_mgr.expand_0based_extruder_ids(used_filaments, num_physical);
            this->set_slice_used_filaments(first_layer_used_filaments, used_filaments);
        }
        else {
            tool_ordering = this->tool_ordering();
            tool_ordering.assign_custom_gcodes(*this);

            std::vector<unsigned int> first_layer_used_filaments;
            if (!tool_ordering.empty())
                first_layer_used_filaments = tool_ordering.front().extruders;
            std::vector<unsigned int> used_filaments = tool_ordering.all_extruders();
            const size_t num_physical = m_config.filament_diameter.size();
            m_mixed_filament_mgr.expand_0based_extruder_ids(first_layer_used_filaments, num_physical);
            m_mixed_filament_mgr.expand_0based_extruder_ids(used_filaments, num_physical);
            this->set_slice_used_filaments(first_layer_used_filaments, used_filaments);
            has_wipe_tower = this->has_wipe_tower() && tool_ordering.has_wipe_tower();
            initial_extruder_id = tool_ordering.first_extruder();
            print_object_instances_ordering = chain_print_object_instances(*this);
            append(printExtruders, tool_ordering.tools_for_layer(layers_to_print.front().first).extruders);
        }

        auto objectExtruderMap = getObjectExtruderMap(*this);
        std::vector<std::pair<ObjectID, unsigned int>> objPrintVec;
        for (const PrintInstance* instance : print_object_instances_ordering) {
            const ObjectID& print_object_ID = instance->print_object->id();
            bool existObject = false;
            for (auto& objIDPair : objPrintVec) {
                if (print_object_ID == objIDPair.first) existObject = true;
            }
            if (!existObject && objectExtruderMap.find(print_object_ID) != objectExtruderMap.end())
                objPrintVec.push_back(std::make_pair(print_object_ID, objectExtruderMap.at(print_object_ID)));
        }
        // Orca: Build both the old object-keyed brim map and the per-instance
        // maps used by skirt/brim groups.
        m_brimMap.clear();
        m_brimMapByInstance.clear();
        m_brimMergedObjects.clear();
        m_brimMapByExtruder.clear();
        m_first_layer_convex_hull.points.clear();
        if (this->has_brim()) {
            Polygons islands_area;
            make_brim(*this, this->make_try_cancel(), islands_area, m_brimMap,
                m_brimMapByInstance, objPrintVec, printExtruders,
                &m_objectBrimAreasByInstance);

            // Chameleon brim: reassign brim extrusions to whichever extruder
            // printed the nearest first-layer wall. Off by default (bfsObject),
            // and skipped outright on single-extruder prints so the default
            // path stays byte-identical to pre-chameleon behavior.
            // Also restricted to by-layer printing: in PrintSequence::ByObject mode,
            // GCode::process_layers() builds a separate per-object ToolOrdering for
            // each object in turn (which never runs the whole-print union hook in
            // ToolOrdering.cpp), so GCode::process_layer's foreign-brim emission block
            // would see a populated m_brimMapByExtruder without the matching extruder
            // having been registered for that object's layer - risking a double-emit
            // (once via the normal per-object m_brimMap path, once foreign) or a
            // missed/mis-sequenced foreign run. Keep m_brimMapByExtruder empty in
            // sequential (by-object) mode so both the union hook and the emission
            // block stay no-ops there and by-object prints keep the plain per-object
            // brim behavior (each object's brim prints in its own filament).
            // Edge: a filament loaded only for a chosen brim (brim_filament_id) does not make a plate
            // multi-filament here, so the objects left on Default keep their brims exactly as before.
            if (m_config.brim_filament_source == bfsNearestWall && this->extruders(false, false).size() > 1
                && m_config.print_sequence != PrintSequence::ByObject) {
                // Run-stable object key: objIDPair.first.id (the raw ObjectID) is NOT stable
                // across process runs - confirmed empirically (Task 5 verification): two
                // back-to-back runs of the identical command produced wildly different id
                // values (e.g. 0 vs 2317700280585562421), because ObjectID is an
                // allocation-order/address-derived counter, not a content hash. WallSampleIndex's
                // k-NN tie-break and BrimVoteParams::object_area are both keyed by this value
                // specifically for determinism (see WallSampleIndex.hpp's own comment), so an
                // unstable key silently flips tie votes between otherwise-identical runs,
                // shifting brim-run partition boundaries. Build a small dense ordinal
                // (0, 1, 2, ...) from objPrintVec's own iteration order instead:
                // print_object_instances_ordering (which objPrintVec is derived from) is itself
                // deterministic - model order or chained/arranged layout order, never an
                // address/allocation id - so this ordinal is stable run-to-run even though the
                // underlying ObjectID is not.
                std::map<ObjectID, size_t> object_ordinal;
                for (size_t i = 0; i < objPrintVec.size(); ++i)
                    object_ordinal[objPrintVec[i].first] = i;

                WallSampleIndex wall_idx;
                std::map<size_t, double> object_area;
                // Chameleon brim fallback (spec-mandated): an object that contributes zero
                // layer-0 wall samples (e.g. its first layer is entirely support, no walls of
                // its own) has no basis for a nearest-wall vote. Rather than let it fall through
                // to whatever an empty-candidate vote produces, keep its brim on the object's own
                // filament for its whole run - tracked here via a wall_idx size delta per object,
                // acted on below by skipping the partition pass for these objects entirely.
                std::map<ObjectID, bool> zero_sample_objects;

                for (const auto& objIDPair : objPrintVec) {
                    const PrintObject* object = this->get_object(objIDPair.first);
                    if (object == nullptr || object->layers().empty())
                        continue;
                    const size_t object_key = object_ordinal.at(objIDPair.first);
                    const Layer* layer0     = object->layers().front();

                    double area_sum = 0.0;
                    for (const ExPolygon& ex : layer0->lslices)
                        area_sum += ex.area() * SCALING_FACTOR * SCALING_FACTOR;
                    object_area[object_key] = area_sum;

                    const size_t samples_before = wall_idx.size();
                    for (const PrintInstance& instance : object->instances())
                        for (const LayerRegion* lr : layer0->regions()) {
                            chameleon_collect_wall_samples(&lr->perimeters, lr->region(),
                                instance.shift, object_key, wall_idx);
                        }
                    if (wall_idx.size() == samples_before) {
                        zero_sample_objects[objIDPair.first] = true;
                        BOOST_LOG_TRIVIAL(warning) << "Chameleon brim: object id " << objIDPair.first.id
                            << " contributed zero layer-0 wall samples; keeping its brim on the "
                               "object's own filament instead of nearest-wall assignment.";
                    }
                }

                BrimVoteParams vote_params;
                vote_params.object_area = object_area;

                for (auto& brimEntry : m_brimMap) {
                    if (zero_sample_objects.count(brimEntry.first))
                        continue; // fallback: leave this object's brim on its own filament, untouched
                    // Edge precedence (owner decision): a chosen brim filament (brim_filament_id > 0) wins over
                    // Nearest wall. The object's whole brim stays in its per-instance brims and prints once, in
                    // the chosen filament's pass (GCode::generate_object_brim). Its walls still vote above, so
                    // the brims of its neighbours are partitioned exactly as before.
                    if (const PrintObject *chosen = this->get_object(brimEntry.first);
                        chosen != nullptr && chosen->config().brim_filament_id.value > 0)
                        continue;
                    const auto obj_it = std::find_if(objPrintVec.begin(), objPrintVec.end(),
                        [&brimEntry](const std::pair<ObjectID, unsigned int>& pr) { return pr.first == brimEntry.first; });
                    if (obj_it == objPrintVec.end())
                        continue;
                    const unsigned own_extruder_0based = obj_it->second > 0 ? obj_it->second - 1 : 0;
                    vote_params.fallback_extruder = own_extruder_0based;

                    ExtrusionEntityCollection kept;
                    std::map<unsigned, ExtrusionEntityCollection> foreign;
                    partition_brim_by_wall(brimEntry.second, own_extruder_0based, wall_idx, vote_params, kept, foreign);
                    // I2: release the original entities before the move-assign below replaces
                    // them - ExtrusionEntityCollection::operator=(&&) just overwrites the
                    // raw-pointer `entities` vector without deleting what it pointed to (unlike
                    // the copy-assign operator, which does call clear() first), so skipping this
                    // leaks every original brim entity on every nearest_wall slice. `kept`/`foreign`
                    // above already hold independent entities (new paths, or the original pointers
                    // themselves reassigned into `kept` - never both), so this clear() cannot
                    // double-free anything partition_brim_by_wall handed back to us.
                    brimEntry.second.clear();
                    // Edge (Orca #14683 port): the skirt/brim groups print the per-instance brims, so
                    // drop this object's instance brims too; the partitions above print them instead.
                    for (auto it = m_brimMapByInstance.begin(); it != m_brimMapByInstance.end();)
                        it = it->first.object_id == brimEntry.first ? m_brimMapByInstance.erase(it) : std::next(it);
                    // Root-cause fix (GUI validation): the per-object brim print site in
                    // GCode::process_layer runs under whichever extruder prints that object
                    // FIRST on layer 0 - not necessarily own_extruder - so leaving the kept
                    // (own-voted) runs in m_brimMap printed them in an arbitrary filament.
                    // Route the own partition through m_brimMapByExtruder as well: every run
                    // then prints under exactly the extruder it was voted for, via the
                    // toolchange-ordered emission block. m_brimMap stays EMPTY for partitioned
                    // objects (the legacy per-object site prints nothing for them).
                    if (!kept.entities.empty())
                        m_brimMapByExtruder[brimEntry.first][own_extruder_0based] = std::move(kept);
                    for (auto& foreignEntry : foreign) {
                        if (foreignEntry.second.entities.empty())
                            continue;
                        m_brimMapByExtruder[brimEntry.first][foreignEntry.first] = std::move(foreignEntry.second);
                    }
                }
            }

            // Chameleon brim: union foreign-extruder brim partitions into the first layer's
            // LayerTools.extruders of the ToolOrdering object GCode actually consumes
            // (m_tool_ordering; m_wipe_tower_data.tool_ordering is a reference to this same
            // object - see WipeTowerData's private ctor above). This MUST run here, after the
            // partition pass above has populated m_brimMapByExtruder, rather than inside
            // ToolOrdering's own constructor: psWipeTower - which constructs/assigns
            // m_tool_ordering, both via _make_wipe_tower() and the plain-ToolOrdering(*this, ...)
            // branch - runs BEFORE psSkirtBrim, so a ctor-time hook always observed an empty map
            // on a fresh slice.
            if (!m_brimMapByExtruder.empty()) {
                if (m_tool_ordering.empty()) {
                    // Belt-and-braces: the ToolOrdering GCode consumes isn't available on this
                    // path (should not happen given the ByObject gate above, but brim geometry
                    // must never be silently dropped) - fold every foreign partition back into
                    // its object's own-extruder brim collection instead of leaving it stranded
                    // and unregistered (which GCode::process_layer would then never visit).
                    for (auto& brimEntry : m_brimMapByExtruder) {
                        ExtrusionEntityCollection& own = m_brimMap[brimEntry.first];
                        for (auto& foreignEntry : brimEntry.second)
                            own.append(std::move(foreignEntry.second.entities));
                        // Edge (Orca #14683 port): groups print per-instance brims; the first
                        // instance carries the merged brim of the whole object.
                        m_brimMapByInstance[ObjectInstanceID{ brimEntry.first, 0 }] = own;
                        m_brimMergedObjects.insert(brimEntry.first);
                    }
                    BOOST_LOG_TRIVIAL(warning) << "Chameleon brim: ToolOrdering unavailable after brim "
                        "partitioning; merged all foreign-extruder brim runs back into their "
                        "object's own extruder instead of dropping them.";
                    m_brimMapByExtruder.clear();
                } else {
                    // Do NOT sort/dedup this vector with sort_remove_duplicates(): by this point
                    // its order is semantically load-bearing, not incidental - reorder_extruders()
                    // has already picked which extruder leads (the requested first_extruder, or a
                    // soluble-first swap ahead of the prime tower) and, for layer 0 specifically,
                    // applied apply_first_layer_order()'s user-configured sequence. A numeric sort
                    // here would silently discard all of that ordering. Instead, append any brim
                    // extruder not already present to the end (dedup via linear find,
                    // order-preserving) so it simply prints last on layer 0.
                    LayerTools& first_layer_tools = m_tool_ordering.tools_for_layer(m_tool_ordering.front().print_z);
                    for (const auto& obj_entry : m_brimMapByExtruder)
                        for (const auto& per_extruder : obj_entry.second) {
                            unsigned int extruder_id = per_extruder.first;
                            if (std::find(first_layer_tools.extruders.begin(), first_layer_tools.extruders.end(), extruder_id)
                                == first_layer_tools.extruders.end())
                                first_layer_tools.extruders.push_back(extruder_id);
                        }
                }
            }

            for (Polygon& poly_ex : islands_area)
                poly_ex.douglas_peucker(SCALED_RESOLUTION);
            for (Polygon &poly : union_(this->first_layer_islands(), islands_area))
                append(m_first_layer_convex_hull.points, std::move(poly.points));
        }


        if (has_skirt() || has_infinite_skirt() || has_brim()) {
            // Generate skirt/brim groups after brim so per-object and draft-shield footprints
            // include brims when grouping and offsetting skirt loops.
            assert(m_skirt.empty());
            _make_skirt();
            if (m_config.print_sequence == PrintSequence::ByObject &&
                m_config.skirt_type == stPerObject &&
                this->has_shared_per_object_skirt()) {
                throw Slic3r::SlicingError(L("Per-object skirts cannot fit between the objects in By object print sequence.\n\nMove the objects farther apart, reduce brim/skirt size, switch Skirt type to Combined, or switch Print sequence to By layer."));
            }
        }

        this->finalize_first_layer_convex_hull();
        this->check_brim_fin_neighbours();
        // Mixed layer heights (PR 3): the tower made against the objects where they stand now. Here and not in psWipeTower:
        // moving the tower or an object re-runs this step only.
        if (this->has_wipe_tower() && m_wipe_tower_data.tool_ordering.mixed_layering())
            this->warn_mixed_layering_tower_placement(this->estimate_plate_wipe_tower_footprint());
        this->set_done(psSkirtBrim);
        if (m_pipeline_plugin_active) run_pipeline_hook(SlicingPipelineStepPlugin::psSkirtBrim, nullptr);

        if (time_cost_with_cache) {
            end_time = (long long)Slic3r::Utils::get_current_time_utc();
            *time_cost_with_cache = *time_cost_with_cache + end_time - start_time;
        }
    }
    //BBS
    for_each_object_step([&](PrintObject *obj) {
            return (!use_cache && need_slicing_objects.count(obj) != 0) || (use_cache && re_slicing_objects.count(obj) != 0);
        }, [&](PrintObject *obj) {
            const bool was_done = obj->is_step_done(posSimplifyPath);
            obj->simplify_extrusion_path();
            if (m_pipeline_plugin_active && !was_done && obj->is_step_done(posSimplifyPath))
                run_pipeline_hook(SlicingPipelineStepPlugin::posSimplifyPath, obj);
        }, [](PrintObject *obj) {
            if (obj->set_started(posSimplifyPath))
                obj->set_done(posSimplifyPath);
            if (obj->set_started(posSimplifyInfill))
                obj->set_done(posSimplifyInfill);
            if (obj->set_started(posSimplifySupportPath))
                obj->set_done(posSimplifySupportPath);
        });

    // BBS
    bool has_adaptive_layer_height = false;
    for (PrintObject* obj : m_objects) {
        if (obj->model_object()->layer_height_profile.empty() == false) {
            has_adaptive_layer_height = true;
            break;
        }
    }
    // TODO adaptive layer height won't work with conflict checker because m_fake_wipe_tower's path is generated using fixed layer height
    if(!m_no_check && !has_adaptive_layer_height)
    {
        using Clock                 = std::chrono::high_resolution_clock;
        auto            startTime   = Clock::now();
        auto            conflictRes = ConflictChecker::find_inter_of_lines_in_diff_objs(m_objects, this->conflict_towers());
        auto            endTime     = Clock::now();
        volatile double seconds     = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime).count() / (double) 1000;
        BOOST_LOG_TRIVIAL(info) << "gcode path conflicts check takes " << seconds << " secs.";

        m_conflict_result = conflictRes;
        if (conflictRes.has_value()) {
            BOOST_LOG_TRIVIAL(error) << boost::format("gcode path conflicts found between %1% and %2%")%conflictRes.value()._objName1 %conflictRes.value()._objName2;
        }
    }

    BOOST_LOG_TRIVIAL(info) << "Slicing process finished." << log_memory_info();

    EDGE_LIFECYCLE_FIRE(LifecycleEvent::SliceGeometryFinished,
        ctx.id                 = std::to_string(m_model.id().id);
        ctx.name               = get_model_name();
        ctx.code               = LifecycleEvtCode::Ok;
        ctx.cancellation_check = [this]() { return canceled(); };);
}

// G-code export process, running at a background thread.
// The export_gcode may die for various reasons (fails to process filename_format,
// write error into the G-code, cannot execute post-processing scripts).
// It is up to the caller to show an error message.
std::string Print::export_gcode(const std::string& path_template, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb)
{
    // output everything to a G-code file
    // The following call may die if the filename_format template substitution fails.
    std::string path = this->output_filepath(path_template);
    std::string message;
    if (!path.empty() && result == nullptr) {
        // Only show the path if preview_data is not set -> running from command line.
        message = L("Exporting G-code");
        message += " to ";
        message += path;
    } else
        message = L("Generating G-code");
    this->set_status(80, message);

    // The following line may die for multiple reasons.
    GCode gcode;
    //BBS: compute plate offset for gcode-generator
    const Vec3d origin = this->get_plate_origin();
    gcode.set_gcode_offset(origin(0), origin(1));
    gcode.do_export(this, path.c_str(), result, thumbnail_cb);

    //BBS
    // `result` is optional and documented as such by the `result == nullptr` branch
    // above ("running from command line"), so it must be null-checked here too.
    // Dereferencing it unconditionally segfaulted every caller that passes nullptr -
    // which is every Slic3r::Test::gcode() call in tests/fff_print, taking the whole
    // fff_print_tests binary down mid-run.
    if (result != nullptr)
        result->conflict_result = m_conflict_result;
    return path.c_str();
}

void Print::_make_skirt()
{
    m_skirt_split_for_reach = false;
    this->make_skirt_brim_groups();
    // A dual-nozzle printer: no nozzle may reach round the whole plate. Each object's own filament then lays a skirt round
    // it. Not printing object by object: the clearance between the objects was checked without skirts of their own, and
    // the skirt is cut at export instead, as it is where the parts of the plate are one group anyway. Nor in Copy / Mirror,
    // where one head lays every skirt and skirts of their own reach no further.
    if (m_print_mode.copy_or_mirror() || m_config.skirt_type != stCombined || m_config.print_sequence == PrintSequence::ByObject || this->combined_skirt_within_reach())
        return;
    const auto skirts = [this]() {
        return std::count_if(m_skirt_brim_groups.begin(), m_skirt_brim_groups.end(), [](const SkirtBrimGroup &group) { return !group.skirt.empty(); });
    };
    m_skirt_split_for_reach = true;
    m_skirt_convex_hull.clear();
    this->make_skirt_brim_groups();
    if (skirts() > 1) {
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                                      _u8L("Skirt laid per object: no nozzle reaches around the whole plate."),
                                      PrintStateBase::SlicingSkirtPerObjectForReach);
        return;
    }
    m_skirt_split_for_reach = false;
    m_skirt_convex_hull.clear();
    this->make_skirt_brim_groups();
}

bool Print::combined_skirt_within_reach() const
{
    const NozzleReach reach(*this);
    if (reach.empty())
        return true;
    const auto group = std::find_if(m_skirt_brim_groups.begin(), m_skirt_brim_groups.end(), [](const SkirtBrimGroup &g) { return !g.skirt.empty(); });
    if (group == m_skirt_brim_groups.end())
        return true;
    int    loaded = -1, layer = -1;
    size_t laid   = 0;
    for (const LayerTools &tools : m_tool_ordering) {
        ++layer;
        const std::vector<unsigned int> order = tools.nominal_extruder_order(loaded);
        if (order.empty())
            continue;
        if (tools.has_skirt && (this->has_infinite_skirt() || laid < size_t(std::max(0, m_config.skirt_height.value)))) {
            const size_t first_loop = laid > 0 && m_config.single_loop_draft_shield ? group->skirt.entities.size() - 1 : 0;
            if (!skirt_layer_filament(*this, reach, group->skirt, first_loop, order, loaded, layer).reached)
                return false;
            ++laid;
        }
        loaded = int(order.back());
    }
    return true;
}

void Print::make_skirt_brim_groups()
{
    const bool generate_skirt = this->has_skirt() || this->has_infinite_skirt();

    // First off we need to decide how tall the skirt must be.
    // The skirt_height option from config is expressed in layers, but our
    // object might have different layer heights, so we need to find the print_z
    // of the highest layer involved.
    // Note that unless has_infinite_skirt() == true
    // the actual skirt might not reach this $skirt_height_z value since the print
    // order of objects on each layer is not guaranteed and will not generally
    // include the thickest object first. It is just guaranteed that a skirt is
    // prepended to the first 'n' layers (with 'n' = skirt_height).
    // $skirt_height_z in this case is the highest possible skirt height for safety.
    coordf_t skirt_height_z = 0.;
    if (generate_skirt) {
        for (const PrintObject *object : m_objects) {
            size_t skirt_layers = this->has_infinite_skirt() ?
                object->layer_count() :
                std::min(size_t(m_config.skirt_height.value), object->layer_count());
            // `skirt_layers` is 0 when the object sliced to no layers at all, or when
            // skirt_height is 0. `skirt_layers - 1` is size_t arithmetic, so it wrapped to
            // SIZE_MAX and indexed m_layers far out of bounds - a segfault, not a bad value.
            if (skirt_layers == 0)
                continue;
            skirt_height_z = std::max(skirt_height_z, object->m_layers[skirt_layers-1]->print_z);
        }
    }

    struct ObjectSkirtHull {
        PrintObject* object;
        Polygon      hull;
    };

    // Orca: Build one local occupied hull per object from object/support
    // geometry up to skirt height. Instances translate this hull later.
    std::vector<ObjectSkirtHull> object_convex_hulls;
    for (PrintObject *object : m_objects) {
        Points object_points;
        // Get object layers up to skirt_height_z.
        for (const Layer *layer : object->m_layers) {
            if (generate_skirt && layer->print_z > skirt_height_z)
                break;
            for (const ExPolygon &expoly : layer->lslices)
                // Collect the outer contour points only, ignore holes for the calculation of the convex hull.
                append(object_points, expoly.contour.points);
        }
        // Get support layers up to skirt_height_z.
        for (const SupportLayer *layer : object->support_layers()) {
            if (generate_skirt && layer->print_z > skirt_height_z)
                break;
            layer->support_fills.collect_points(object_points);
        }

        object_convex_hulls.push_back({ object, Slic3r::Geometry::convex_hull(object_points) });
    }

    if (object_convex_hulls.empty())
        return;

    this->throw_if_canceled();

    // Skirt may be printed on several layers, having distinct layer heights,
    // but loops must be aligned so can't vary width/spacing
    // TODO: use each extruder's own flow
    double initial_layer_print_height = this->skirt_first_layer_height();
    Flow   flow = this->skirt_flow();
    float  spacing = flow.spacing();
    double mm3_per_mm = flow.mm3_per_mm();

    std::vector<size_t> extruders;
    std::vector<double> extruders_e_per_mm;
    {
        auto set_extruders = this->extruders();
        extruders.reserve(set_extruders.size());
        extruders_e_per_mm.reserve(set_extruders.size());
        for (auto &extruder_id : set_extruders) {
            extruders.push_back(extruder_id);
            extruders_e_per_mm.push_back(Extruder((unsigned int)extruder_id, &m_config, m_config.single_extruder_multi_material).e_per_mm(mm3_per_mm));
        }
    }

    // Initial skirt centerline offset from the occupied outline.
    // The skirt will touch the occupied outline if skirt_distance is zero.
    // Generate loops inward to outward; callers reverse them before G-code export.
    // Loop while we have less skirts than required or any extruder hasn't reached the min length if any.
    auto append_skirt_loops_for_hull = [&](const Polygon& hull, ExtrusionEntityCollection& dst, bool collect_skirt_hull) {
        float distance = float(scale_(m_config.skirt_distance.value - spacing/2.));
        std::vector<coordf_t> extruded_length(extruders.size(), 0.);
        for (size_t i = m_config.skirt_loops, extruder_idx = 0; i > 0; -- i) {
            this->throw_if_canceled();
            // Offset the skirt outside.
            distance += float(scale_(spacing));
            // Generate the skirt centerline.
            Polygon loop;
            {
                // Orca: the hull already represents the occupied outline used for this skirt.
                Polygons loops = offset(hull, distance, jtRound, float(scale_(0.1)));
                Geometry::simplify_polygons(loops, scale_(0.05), &loops);
			    if (loops.empty())
				    break;
			    loop = loops.front();
            }
            // Extrude the skirt loop.
            ExtrusionLoop eloop(elrSkirt);
            eloop.paths.emplace_back(ExtrusionPath(
                ExtrusionPath(
                    erSkirt,
                    (float)mm3_per_mm,         // this will be overridden at G-code export time
                    flow.width(),
				    (float)initial_layer_print_height  // this will be overridden at G-code export time
                )));
            eloop.paths.back().polyline = loop.split_at_first_point();
            dst.append(eloop);
            if (m_config.min_skirt_length.value > 0) {
                // The skirt length is limited. Sum the total amount of filament length extruded, in mm.
                extruded_length[extruder_idx] += unscale<double>(loop.length()) * extruders_e_per_mm[extruder_idx];
                if (extruded_length[extruder_idx] < m_config.min_skirt_length.value) {
                    // Not extruded enough yet with the current extruder. Add another loop.
                    if (i == 1)
                        ++ i;
                } else {
                    assert(extruded_length[extruder_idx] >= m_config.min_skirt_length.value);
                    // Enough extruded with the current extruder. Extrude with the next one,
                    // until the prescribed number of skirt loops is extruded.
                    if (extruder_idx + 1 < extruders.size())
                        ++ extruder_idx;
                }
            } else {
                // The skirt length is not limited, extrude the skirt with the 1st extruder only.
            }
        }

        if (collect_skirt_hull)
            for (Polygon &poly : offset(hull, distance + 0.5f * float(scale_(spacing)), jtRound, float(scale_(0.1))))
                append(m_skirt_convex_hull, std::move(poly.points));
    };

    m_skirt.clear();
    m_skirt_brim_groups.clear();
    m_has_shared_per_object_skirt = false;
    for (const ObjectSkirtHull& object_hull : object_convex_hulls)
        object_hull.object->m_skirt.clear();

    if (m_config.skirt_type == stCombined || m_config.skirt_type == stPerObject) {
        struct SkirtBrimGroupItem {
            Points       occupied_points;
            ObjectID     object_id;
            size_t       instance_id;
            bool         emits_skirt;
        };

        // Orca: Each object instance can emit skirt/brim. Wipe tower is only an
        // obstacle here; it may merge nearby items, but does not emit anything.
        std::vector<SkirtBrimGroupItem> group_items;
        const coord_t grouping_offset = scale_(m_config.skirt_distance.value + m_config.skirt_loops.value * spacing);
        for (const ObjectSkirtHull& object_hull : object_convex_hulls) {
            PrintObject* object = object_hull.object;
            std::vector<size_t> object_item_indices;
            object_item_indices.reserve(object->instances().size());
            for (size_t instance_idx = 0; instance_idx < object->instances().size(); ++instance_idx) {
                const PrintInstance &instance = object->instances()[instance_idx];
                Points copy_points = object_hull.hull.points;
                for (Point &pt : copy_points)
                    pt += instance.shift;
                if (copy_points.size() < 3)
                    continue;

                object_item_indices.push_back(group_items.size());
                group_items.push_back({ std::move(copy_points), object->id(), instance_idx, true });
            }

            for (size_t item_idx : object_item_indices) {
                const ObjectInstanceID key{ object->id(), group_items[item_idx].instance_id };
                if (auto instance_brim_it = m_objectBrimAreasByInstance.find(key); instance_brim_it != m_objectBrimAreasByInstance.end())
                    for (const ExPolygon& area : instance_brim_it->second)
                        append(group_items[item_idx].occupied_points, area.contour.points);
            }
        }

        // Orca: the wipe tower contributes occupied area, but does not emit a skirt by itself.
        Points wipe_tower_points = this->first_layer_wipe_tower_corners();
        if (wipe_tower_points.size() >= 3)
            group_items.push_back({ std::move(wipe_tower_points), ObjectID(), size_t(-1), false });
        // Per-object prime towers, likewise.
        for (Points &tower_points : this->object_towers_first_layer_corners())
            if (tower_points.size() >= 3)
                group_items.push_back({ std::move(tower_points), ObjectID(), size_t(-1), false });

        std::vector<size_t> parent(group_items.size());
        std::iota(parent.begin(), parent.end(), 0);
        // Orca: Use union-find so touching items can be merged while scanning.
        auto find_parent = [&parent](size_t idx) {
            while (parent[idx] != idx) {
                parent[idx] = parent[parent[idx]];
                idx = parent[idx];
            }
            return idx;
        };
        auto unite = [&parent, &find_parent](size_t a, size_t b) {
            a = find_parent(a);
            b = find_parent(b);
            if (a != b)
                parent[b] = a;
        };

        // Orca: Combined skirt starts with all items in the same group.
        if (!this->skirt_per_object() && !group_items.empty())
            for (size_t i = 1; i < group_items.size(); ++i)
                unite(0, i);

        auto build_skirt_brim_groups = [&]() {
            struct SkirtBrimGroupData {
                Points                                           points;
                std::vector<ObjectInstanceID>                    instances;
                bool                                             emits_skirt = false;
            };

            std::map<size_t, SkirtBrimGroupData> grouped;
            for (size_t i = 0; i < group_items.size(); ++i) {
                SkirtBrimGroupData& group = grouped[find_parent(i)];
                append(group.points, group_items[i].occupied_points);
                if (group_items[i].object_id.valid())
                    group.instances.push_back({ group_items[i].object_id, group_items[i].instance_id });
                group.emits_skirt = group.emits_skirt || group_items[i].emits_skirt;
            }
            return grouped;
        };

        bool groups_changed = this->skirt_per_object();
        while (groups_changed) {
            groups_changed = false;
            auto grouped_points = build_skirt_brim_groups();
            std::vector<std::pair<size_t, Polygon>> group_envelopes;
            for (const auto& [root, group] : grouped_points) {
                if (group.points.size() < 3)
                    continue;

                // Orca: Only skirt-emitting groups are expanded by skirt distance;
                // obstacle-only groups stay at their occupied outline.
                Polygon envelope = Geometry::convex_hull(group.points);
                if (group.emits_skirt) {
                    // Orca: If the expanded skirt outline touches another group
                    // or obstacle, merge them and run the pass again.
                    Polygons envelopes = offset(envelope, grouping_offset, jtRound, float(scale_(0.1)));
                    if (envelopes.empty())
                        continue;
                    envelope = std::move(envelopes.front());
                }
                group_envelopes.emplace_back(root, std::move(envelope));
            }

            for (size_t i = 0; i < group_envelopes.size(); ++i) {
                for (size_t j = i + 1; j < group_envelopes.size(); ++j) {
                    const size_t root_i = find_parent(group_envelopes[i].first);
                    const size_t root_j = find_parent(group_envelopes[j].first);
                    if (root_i != root_j && !intersection(group_envelopes[i].second, group_envelopes[j].second).empty()) {
                        unite(root_i, root_j);
                        groups_changed = true;
                    }
                }
            }
        }

        // Edge: a brim merged for a whole object (nearest-wall fallback, kept on instance 0) is
        // shared by all of that object's instances.
        auto brim_owners = [this](const ObjectInstanceID& instance) {
            std::vector<ObjectInstanceID> owners;
            const PrintObject* object = m_brimMergedObjects.count(instance.object_id) ? this->get_object(instance.object_id) : nullptr;
            if (object == nullptr)
                return std::vector<ObjectInstanceID>{ instance };
            for (size_t i = 0; i < object->instances().size(); ++i)
                owners.push_back({ instance.object_id, i });
            return owners;
        };
        const bool keep_brim_areas = !NozzleReach(*this).empty();
        auto make_brims_for_skirt_brim_group = [this, &brim_owners, keep_brim_areas](const std::vector<ObjectInstanceID>& group_instances) {
            std::vector<SkirtBrimGroup::Brim> brims;
            std::vector<ObjectInstanceID> brim_instances;
            for (const ObjectInstanceID& instance : group_instances) {
                const auto brim_it = m_brimMapByInstance.find(instance);
                if (brim_it != m_brimMapByInstance.end() && !brim_it->second.empty())
                    brim_instances.push_back(instance);
            }

            // None for a brim merged from several copies: its lines are cut instead.
            auto brim_area = [this, keep_brim_areas](const ObjectInstanceID& instance) {
                const auto area = m_objectBrimAreasByInstance.find(instance);
                return keep_brim_areas && area != m_objectBrimAreasByInstance.end() && m_brimMergedObjects.count(instance.object_id) == 0 ?
                    area->second : ExPolygons();
            };
            const bool combine_group_brims = m_config.combine_brims && brim_instances.size() > 1;
            if (!combine_group_brims) {
                for (const ObjectInstanceID& instance : brim_instances)
                    brims.push_back({ m_brimMapByInstance.at(instance), brim_owners(instance), brim_area(instance) });
                return brims;
            }

            std::vector<size_t> brim_parent(brim_instances.size());
            std::iota(brim_parent.begin(), brim_parent.end(), 0);
            auto find_brim_parent = [&brim_parent](size_t idx) {
                while (brim_parent[idx] != idx) {
                    brim_parent[idx] = brim_parent[brim_parent[idx]];
                    idx = brim_parent[idx];
                }
                return idx;
            };
            auto unite_brims = [&brim_parent, &find_brim_parent](size_t a, size_t b) {
                a = find_brim_parent(a);
                b = find_brim_parent(b);
                if (a != b)
                    brim_parent[b] = a;
            };

            const coord_t brim_contact_distance = coord_t(brim_flow().scaled_spacing() * 2.);
            // Orca #17655: a brim with a chosen filament is only combined with brims chosen the same,
            // so every combined brim still prints with one filament.
            auto chosen_brim_filament = [this](const ObjectInstanceID& instance) {
                const PrintObject* object = this->get_object(instance.object_id);
                return object != nullptr ? object->config().brim_filament_id.value : 0;
            };
            // A brim that goes down with its object's bed slab has a height and a layer of its own.
            auto slab_brim = [this](const ObjectInstanceID& instance) {
                const PrintObject* object = this->get_object(instance.object_id);
                return object != nullptr && this->slab_brim_region(*object) != nullptr;
            };
            for (size_t i = 0; i < brim_instances.size(); ++i) {
                const auto area_i = m_objectBrimAreasByInstance.find(brim_instances[i]);
                if (area_i == m_objectBrimAreasByInstance.end() || slab_brim(brim_instances[i]))
                    continue;
                for (size_t j = i + 1; j < brim_instances.size(); ++j) {
                    if (chosen_brim_filament(brim_instances[i]) != chosen_brim_filament(brim_instances[j]) || slab_brim(brim_instances[j]))
                        continue;
                    const auto area_j = m_objectBrimAreasByInstance.find(brim_instances[j]);
                    if (area_j != m_objectBrimAreasByInstance.end() &&
                        !intersection_ex(offset_ex(area_i->second, brim_contact_distance, jtRound, SCALED_RESOLUTION), area_j->second).empty())
                        unite_brims(i, j);
                }
            }

            std::map<size_t, std::vector<ObjectInstanceID>> combined_brim_ids;
            for (size_t i = 0; i < brim_instances.size(); ++i)
                combined_brim_ids[find_brim_parent(i)].push_back(brim_instances[i]);

            for (const auto& [_, instances] : combined_brim_ids) {
                if (instances.size() == 1) {
                    const ObjectInstanceID& instance = instances.front();
                    brims.push_back({ m_brimMapByInstance.at(instance), brim_owners(instance), brim_area(instance) });
                    continue;
                }

                ExPolygons combined_area;
                for (const ObjectInstanceID& instance : instances)
                    expolygons_append(combined_area, m_objectBrimAreasByInstance.at(instance));
                combined_area = union_ex(combined_area);
                const float scaled_resolution  = float(scaled(m_config.resolution.value));
                const float brim_cleanup_delta = std::max(scaled_resolution, float(SCALED_EPSILON));
                combined_area = offset2_ex(combined_area, brim_cleanup_delta, -brim_cleanup_delta, jtRound, scaled_resolution);

                Polygons islands_area;
                brims.push_back({ makeBrimInfillFromPlateCoordinates(combined_area, *this, islands_area, this->brim_flow()), instances,
                                  keep_brim_areas ? combined_area : ExPolygons() });
            }

            return brims;
        };

        auto grouped_points = build_skirt_brim_groups();
        for (auto& [_, group] : grouped_points) {
            if (!group.emits_skirt || group.points.size() < 3)
                continue;
            // Orca: Group points already include the occupied outline, so don't
            // add skirt distance here again.
            ExtrusionEntityCollection group_skirt;
            if (generate_skirt)
                append_skirt_loops_for_hull(Geometry::convex_hull(group.points), group_skirt, true);
            // Edge: only a skirt that really has loops can be shared (skirt_loops 0 keeps skirt_height > 0).
            if (generate_skirt && this->skirt_per_object() && group.instances.size() > 1 && !group_skirt.empty())
                m_has_shared_per_object_skirt = true;
            std::vector<SkirtBrimGroup::Brim> group_brims = make_brims_for_skirt_brim_group(group.instances);
            if (!group_skirt.empty()) {
                group_skirt.reverse();
                // Orca: Keep m_skirt filled for code that still reads a flat
                // skirt collection.
                m_skirt.append(group_skirt.entities);
            }
            if (!group_skirt.empty() || !group_brims.empty())
                m_skirt_brim_groups.push_back({ std::move(group_skirt), std::move(group.instances), std::move(group_brims) });
        }
    }
}

Polygons Print::first_layer_islands() const
{
    Polygons islands;
    for (PrintObject *object : m_objects) {
        Polygons object_islands;
        for (ExPolygon &expoly : object->m_layers.front()->lslices)
            object_islands.push_back(expoly.contour);
        if (!object->support_layers().empty()) {
            if (object->support_layers().front()->support_type==stInnerNormal)
                object->support_layers().front()->support_fills.polygons_covered_by_spacing(object_islands, float(SCALED_EPSILON));
            else if(object->support_layers().front()->support_type==stInnerTree) {
                ExPolygons &expolys_first_layer = object->m_support_layers.front()->lslices;
                for (ExPolygon &expoly : expolys_first_layer) { object_islands.push_back(expoly.contour); }
            }
        }
        islands.reserve(islands.size() + object_islands.size() * object->instances().size());
        for (const PrintInstance &instance : object->instances())
            for (Polygon &poly : object_islands) {
                islands.push_back(poly);
                islands.back().translate(instance.shift);
            }
    }
    return islands;
}

WipeTowerType Print::wipe_tower_type() const
{
    // As upstream: the vendor flag (set by the GUI and the CLI before slicing) makes it Type1 on a
    // Bambu Lab printer; otherwise the printer's wipe_tower_type, Type2 by default. Not
    // resolve_wipe_tower_type(): its printer_model test would also catch a non-Bambu-vendor preset
    // with a Bambu Lab model, which sliced with WipeTower2 before this option existed.
    return is_BBL_printer() ? WipeTowerType::Type1 : m_config.wipe_tower_type.value;
}

Points Print::first_layer_wipe_tower_corners(bool check_wipe_tower_existance) const
{
    Points corners;
    if (check_wipe_tower_existance && (!has_wipe_tower() || m_wipe_tower_data.tool_changes.empty()))
        return corners;
    if (m_config.wipe_tower_wall_type.value == WipeTowerWallType::wtwRib && m_wipe_tower_data.wipe_tower_mesh_data.has_value() &&
        m_wipe_tower_data.wipe_tower_mesh_data->bottom.size() > 4) {
        // A rib tower (Bambu Lab, and since Orca #15035 WipeTower2 too): its generated first-layer
        // outline, brim included.
        Polygon outline = m_wipe_tower_data.wipe_tower_mesh_data->bottom;
        outline.rotate(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value));
        outline.translate(Point(scale_(m_config.wipe_tower_x.get_at(m_plate_index) + m_origin(0)), scale_(m_config.wipe_tower_y.get_at(m_plate_index) + m_origin(1))));
        return outline.points;
    }
    {
        double width = m_config.prime_tower_width + 2*m_wipe_tower_data.brim_width;
        double depth = m_wipe_tower_data.depth + 2*m_wipe_tower_data.brim_width;
        Vec2d pt0(-m_wipe_tower_data.brim_width, -m_wipe_tower_data.brim_width);
        
        // First the corners.
        std::vector<Vec2d> pts = { pt0,
                                   Vec2d(pt0.x()+width, pt0.y()),
                                   Vec2d(pt0.x()+width, pt0.y()+depth),
                                   Vec2d(pt0.x(),pt0.y()+depth)
                                 };

        // Now the stabilization cone, which only a cone wall prints. The configured
        // cone angle stays in the config for rectangle and rib walls (the setting is
        // hidden unless the wall is Cone), so using it here reserved a phantom
        // first-layer footprint. The Bambu rib path above already uses the generated
        // outline; this fallback is the non-Bambu WipeTower2 path.
        Vec2d center = (pts[0] + pts[2])/2.;
        const bool   has_cone   = this->wipe_tower_type() == WipeTowerType::Type2 && m_config.wipe_tower_wall_type.value == WipeTowerWallType::wtwCone;
        const double cone_angle = has_cone ? m_config.wipe_tower_cone_angle.value : 0.;
        const auto [cone_R, cone_x_scale] = WipeTower2::get_wipe_tower_cone_base(m_config.prime_tower_width, m_wipe_tower_data.height,
                                                                                m_wipe_tower_data.depth, cone_angle);
        double r = cone_R + m_wipe_tower_data.brim_width;
        for (double alpha = 0.; alpha<2*M_PI; alpha += M_PI/20.)
            pts.emplace_back(center + r*Vec2d(std::cos(alpha)/cone_x_scale, std::sin(alpha)));

        for (Vec2d& pt : pts) {
            pt = Eigen::Rotation2Dd(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value)) * pt;
            //Orca: offset the wipe tower to the plate origin
            pt += Vec2d(m_config.wipe_tower_x.get_at(m_plate_index) + m_origin(0), m_config.wipe_tower_y.get_at(m_plate_index) + m_origin(1));
            corners.emplace_back(Point(scale_(pt.x()), scale_(pt.y())));
        }
    }
    return corners;
}

//SoftFever
Vec2d Print::translate_to_print_space(const Vec2d &point) const {
    //const BoundingBoxf bed_bbox(config().printable_area.values);
    return Vec2d(point(0) - m_origin(0), point(1) - m_origin(1));
}

Vec2d Print::translate_to_print_space(const Point &point) const {
    return Vec2d(unscaled(point.x()) - m_origin(0), unscaled(point.y()) - m_origin(1));
}

FilamentTempType Print::get_filament_temp_type(const std::string& filament_type)
{
    const static std::string HighTempFilamentStr = "high_temp_filament";
    const static std::string LowTempFilamentStr = "low_temp_filament";
    const static std::string HighLowCompatibleFilamentStr = "high_low_compatible_filament";
    static std::unordered_map<std::string, std::unordered_set<std::string>>filament_temp_type_map;

    if (filament_temp_type_map.empty()) {
        fs::path file_path = fs::path(resources_dir()) / "info" / "filament_info.json";
        std::ifstream in(file_path.string());
        json j;
        try{
            j = json::parse(in);
            in.close();
            auto&&high_temp_filament_arr =j[HighTempFilamentStr].get < std::vector<std::string>>();
            filament_temp_type_map[HighTempFilamentStr] = std::unordered_set<std::string>(high_temp_filament_arr.begin(), high_temp_filament_arr.end());
            auto&& low_temp_filament_arr = j[LowTempFilamentStr].get < std::vector<std::string>>();
            filament_temp_type_map[LowTempFilamentStr] = std::unordered_set<std::string>(low_temp_filament_arr.begin(), low_temp_filament_arr.end());
            auto&& high_low_compatible_filament_arr = j[HighLowCompatibleFilamentStr].get < std::vector<std::string>>();
            filament_temp_type_map[HighLowCompatibleFilamentStr] = std::unordered_set<std::string>(high_low_compatible_filament_arr.begin(), high_low_compatible_filament_arr.end());
        }
        catch (const json::parse_error& err){
            in.close();
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << file_path.string() << " got a nlohmann::detail::parse_error, reason = " << err.what();
            filament_temp_type_map[HighTempFilamentStr] = {"ABS","ASA","PC","PA","PA-CF","PA-GF","PA6-CF","PET-CF", "PETG-GF","PPS","PPS-CF","PPA-GF","PPA-CF","ABS-Aero","ABS-GF"};
            filament_temp_type_map[LowTempFilamentStr] = {"PLA","TPU","PLA-CF","PLA-AERO","PVA","BVOH","SBS"};
            filament_temp_type_map[HighLowCompatibleFilamentStr] = { "HIPS","PETG","PCTG","PE","PP","EVA","PE-CF","PP-CF","PP-GF","PHA"};
        }
    }

    if (filament_temp_type_map[HighLowCompatibleFilamentStr].find(filament_type) != filament_temp_type_map[HighLowCompatibleFilamentStr].end())
        return HighLowCompatible;
    if (filament_temp_type_map[HighTempFilamentStr].find(filament_type) != filament_temp_type_map[HighTempFilamentStr].end())
        return HighTemp;
    if (filament_temp_type_map[LowTempFilamentStr].find(filament_type) != filament_temp_type_map[LowTempFilamentStr].end())
        return LowTemp;
    return Undefine;
}

int Print::get_hrc_by_nozzle_type(const NozzleType&type)
{
    static std::map<std::string, int>nozzle_type_to_hrc;
    if (nozzle_type_to_hrc.empty()) {
        fs::path file_path = fs::path(resources_dir()) / "info" / "nozzle_info.json";
        boost::nowide::ifstream in(file_path.string());
        //std::ifstream in(file_path.string());
        json j;
        try {
            j = json::parse(in);
            in.close();
            for (const auto& elem : j["nozzle_hrc"].items())
                nozzle_type_to_hrc[elem.key()] = elem.value();
        }
        catch (const json::parse_error& err) {
            in.close();
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": parse " << file_path.string() << " got a nlohmann::detail::parse_error, reason = " << err.what();
            nozzle_type_to_hrc = {
                {"hardened_steel",55},
                {"stainless_steel",20},
                {"brass",2},
                {"undefine",0}
            };
        }
    }
    auto iter = nozzle_type_to_hrc.find(NozzleTypeEumnToStr[type]);
    if (iter != nozzle_type_to_hrc.end())
        return iter->second;
    //0 represents undefine
    return 0;
}

void Print::check_brim_fin_neighbours()
{
    // The feet on the plate, per object instance; objects without brim fins add nothing (and read nothing).
    struct Foot
    {
        const PrintObject   *object;
        const PrintInstance *instance;
        ExPolygons           area;
    };
    std::vector<Foot> feet;
    for (const PrintObject *object : m_objects) {
        if (! object->has_brim_fins())
            continue;
        const PrintObject *source = object->get_shared_object() != nullptr ? object->get_shared_object() : object;
        if (source->brim_fin_foot().empty())
            continue;
        for (const PrintInstance &instance : object->instances()) {
            ExPolygons area = source->brim_fin_foot();
            for (ExPolygon &e : area)
                e.translate(instance.shift);
            feet.push_back({ object, &instance, std::move(area) });
        }
    }
    if (feet.empty())
        return;

    const PrintObject *first = nullptr;
    std::string        what;
    auto hit = [&first, &what](const PrintObject *object, const std::string &w) {
        if (first == nullptr) {
            first = object;
            what  = w;
        }
    };
    // Every other object instance's first layer, the bed's edge and the plate tower's first layer. All in the frame of
    // PrintInstance::shift and first_layer_wipe_tower_corners(), which include the plate's origin: so the bed is this
    // Print's own printable area less its excluded area, moved to the plate. (Model::getBedPolygon() is plate-local and
    // a global set at the last explicit slice, so every plate but the first, or a printer switched since, read as off it.)
    Polygons      bed;
    {
        Polygon outline;
        outline.points = get_bed_shape(m_config);
        if (outline.size() >= 3) {
            const Vec3d origin3 = this->get_plate_origin();
            const Point origin(scale_(origin3.x()), scale_(origin3.y()));
            outline.translate(origin);
            Polygons excluded = get_bed_excluded_area(m_config);
            for (Polygon &p : excluded)
                p.translate(origin);
            bed = diff(Polygons{ outline }, excluded);
        }
    }
    Polygons      tower;
    if (this->has_wipe_tower()) {
        const Points corners = this->first_layer_wipe_tower_corners();
        if (corners.size() >= 3)
            tower.emplace_back(corners);
    }
    for (const Foot &f : feet) {
        for (const PrintObject *other : m_objects) {
            if (other->layers().empty())
                continue;
            for (const PrintInstance &instance : other->instances()) {
                if (&instance == f.instance)
                    continue;
                ExPolygons islands = other->layers().front()->lslices;
                for (ExPolygon &e : islands)
                    e.translate(instance.shift);
                if (! intersection_ex(f.area, islands).empty())
                    hit(f.object, _u8L("another object"));
            }
        }
        if (! bed.empty() && ! diff_ex(f.area, bed).empty())
            hit(f.object, _u8L("the edge of the build plate"));
        if (! tower.empty() && ! intersection_ex(f.area, tower).empty())
            hit(f.object, _u8L("the prime tower"));
    }
    if (first != nullptr)
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
            Slic3r::format(_u8L("Object %1%: a brim fin's foot reaches %2%. Arrange does not leave room for brim fins: move the "
                                "object, or turn its brim fins off."),
                           first->model_object()->name, what),
            PrintStateBase::SlicingBrimFinsNeighbour);
}

void Print::finalize_first_layer_convex_hull()
{
    append(m_first_layer_convex_hull.points, m_skirt_convex_hull);
    if (m_first_layer_convex_hull.empty()) {
        // Neither skirt nor brim was extruded. Collect points of printed objects from 1st layer.
        for (Polygon &poly : this->first_layer_islands())
            append(m_first_layer_convex_hull.points, std::move(poly.points));
    }
    append(m_first_layer_convex_hull.points, this->first_layer_wipe_tower_corners());
    for (Points &corners : this->object_towers_first_layer_corners())
        append(m_first_layer_convex_hull.points, std::move(corners));
    m_first_layer_convex_hull = Geometry::convex_hull(m_first_layer_convex_hull.points);
}

std::vector<Points> Print::object_towers_first_layer_corners() const
{
    std::vector<Points> out;
    for (const std::unique_ptr<ObjectWipeTower> &tower : m_object_wipe_towers) {
        const WipeTowerData &data = *tower->data;
        Polygon outline;
        if (data.wipe_tower_mesh_data.has_value() && !data.wipe_tower_mesh_data->bottom.empty())
            outline = data.wipe_tower_mesh_data->bottom;
        else {
            const double b = data.brim_width;
            outline.points = { Point::new_scale(-b, -b), Point::new_scale(data.width + b, -b), Point::new_scale(data.width + b, data.depth + b),
                               Point::new_scale(-b, data.depth + b) };
        }
        outline.rotate(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value));
        outline.translate(Point(scale_(tower->pos.x() + m_origin(0)), scale_(tower->pos.y() + m_origin(1))));
        out.push_back(std::move(outline.points));
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Per-object prime towers (PR 3 of tests/design_per_object_prime_towers.md).
// ---------------------------------------------------------------------------------------------

// What normalize_fdm_2 calls the number of objects: print by object builds a prime tower only for a plate with one
// copy on it (the plater and the CLI's tower placement count copies). Several copies of one object are one PrintObject,
// and counting PrintObjects left the tower on for them, so the G-code printed the copies layer by layer.
size_t Print::printed_copies_count() const
{
    size_t count = 0;
    for (const PrintObject *object : m_objects)
        count += object->instances().size();
    return count;
}

bool Print::custom_gcodes_at_height_apply() const
{
    return m_config.print_sequence != PrintSequence::ByObject || this->printed_copies_count() == 1;
}

std::string Print::by_object_custom_gcodes_notice() const
{
    if (this->custom_gcodes_at_height_apply())
        return {};
    const CustomGCode::Info custom_gcodes = m_model.get_curr_plate_custom_gcodes();
    // By layer, a filament change at a height only counts where the objects print with one filament.
    const bool filament_changes = custom_gcodes.mode != CustomGCode::MultiExtruder && this->object_extruders().size() == 1;
    if (std::none_of(custom_gcodes.gcodes.begin(), custom_gcodes.gcodes.end(), [filament_changes](const CustomGCode::Item &item) {
            return item.type != CustomGCode::ToolChange || filament_changes;
        }))
        return {};
    return L("Printing several objects or copies by object: the pauses, filament changes and custom G-code set at a height are "
             "left out. Print by layer to use them.");
}

bool Print::object_towers_requested() const
{
    // enable_prime_tower is still on for a plate printed by object with several copies only when normalize_fdm_2 kept it
    // for prime_tower_per_object (DynamicPrintConfig::keeps_object_prime_towers()); smooth timelapse keeps it too, and
    // keeps its own (refused) behaviour.
    return m_config.prime_tower_per_object.value && m_config.enable_prime_tower.value &&
           m_config.print_sequence == PrintSequence::ByObject && !this->enable_timelapse_print() && !m_config.spiral_mode.value &&
           m_config.filament_diameter.values.size() > 1 && this->printed_copies_count() > 1;
}

std::string Print::object_towers_unsupported_reason() const
{
    // Design D7: these do not combine with per-object towers in phase 1; the copies print without towers, with a notice.
    if (m_config.dithering_local_z_mode.value)
        return L("Prime tower per object does not work with Local-Z dithering. The objects print without prime towers.");
    for (const PrintObject *object : m_objects)
        if (!object->local_z_sublayer_plan().empty())
            return L("Prime tower per object does not work with mixed colour sublayers. The objects print without prime towers.");
    if (hotend_as_extruder(m_config) && this->uses_multiple_nozzle_diameters())
        return L("Prime tower per object does not work with mixed nozzle diameters on this printer. The objects print without prime towers.");
    // What validate() requires of the plate tower (a printer whose wipe_tower_type is set to the Bambu-style tower).
    if (!m_config.use_relative_e_distances)
        return L("Prime tower per object needs relative extruder addressing. The objects print without prime towers.");
    if (m_config.ooze_prevention && m_config.single_extruder_multi_material)
        return L("Prime tower per object does not work with ooze prevention on a single-extruder multi-material printer. "
                 "The objects print without prime towers.");
    return {};
}

std::vector<ConflictTower> Print::conflict_towers() const
{
    std::vector<ConflictTower> towers;
    // Orca: only a tower that is printed can collide with the objects.
    if (this->has_wipe_tower() && m_wipe_tower_data.tool_ordering.has_wipe_tower())
        towers.push_back({ &m_fake_wipe_tower, nullptr });
    for (const std::unique_ptr<ObjectWipeTower> &tower : m_object_wipe_towers)
        towers.push_back({ &tower->walls, tower->instance });
    return towers;
}

const ObjectWipeTower *Print::object_wipe_tower(const PrintInstance *instance) const
{
    for (const std::unique_ptr<ObjectWipeTower> &tower : m_object_wipe_towers)
        if (tower->instance == instance)
            return tower.get();
    return nullptr;
}

// The clearance the sequential check grows every copy by (sequential_print_clearance_valid()'s obj_distance).
static float object_tower_unit_distance(const Print &print)
{
    auto [object_skirt_offset, _] = print.object_skirt_offset();
    return print.is_all_objects_are_short() ? scale_(std::max(0.5f * MAX_OUTER_NOZZLE_DIAMETER, object_skirt_offset) - 0.1) :
                                              scale_(0.5 * sequential_clearance_radius(print.config()) + object_skirt_offset - 0.1);
}

// A copy's outline on the bed (plate origin added, scaled), as sequential_print_clearance_valid() builds it.
static Polygon object_tower_copy_hull(const PrintObject &object, const PrintInstance &instance)
{
    Polygon hull = object.model_object()->convex_hull_2d(Geometry::assemble_transform(
        { 0.0, 0.0, instance.model_instance->get_offset().z() }, instance.model_instance->get_rotation(),
        instance.model_instance->get_scaling_factor(), instance.model_instance->get_mirror()));
    hull.translate(instance.shift - object.center_offset());
    return hull;
}

// A copy and its tower as one clearance unit: the convex hull of both outlines, so the sequential check (which grows one
// polygon per copy) and the placement agree.
static Polygon object_tower_unit(const Polygon &copy_hull, const Polygon &tower)
{
    if (tower.empty())
        return copy_hull;
    Points points = copy_hull.points;
    append(points, tower.points);
    return Geometry::convex_hull(points);
}

static bool object_tower_units_collide(const Polygon &a, const Polygon &b, float distance)
{
    const Polygons ga = offset(a, distance, jtRound, scale_(0.1));
    const Polygons gb = offset(b, distance, jtRound, scale_(0.1));
    return !intersection(ga, gb).empty();
}

// Whether supports or a raft, as sliced, are printed where a prime tower stands. outline: the tower's first layer, brim
// included, in bed coordinates (plate origin added, scaled).
static bool support_in_object_tower(const PrintObjectPtrs &objects, const Polygon &outline, double brim_width)
{
    const float    half_line = float(scale_(0.2));
    const Polygons foot      = offset(outline, half_line);
    // Above the first layer the tower has no brim.
    const Polygons body      = offset(outline, half_line - float(scale_(std::max(0., brim_width))));
    for (const PrintObject *object : objects)
        for (const SupportLayer *layer : object->support_layers()) {
            const Polygons &tower = layer->print_z - layer->height < EPSILON ? foot : body;
            if (tower.empty())
                continue;
            Points points;
            layer->support_fills.collect_points(points);
            for (const auto &[extruder, fills] : layer->interface_by_extruder)
                fills.collect_points(points);
            const BoundingBox reach(points);
            Polylines         lines;
            for (const PrintInstance &instance : object->instances()) {
                Polygons local = tower;
                for (Polygon &polygon : local)
                    polygon.translate(-instance.shift);
                if (!reach.defined || !reach.overlap(get_extents(local)))
                    continue;
                if (lines.empty()) {
                    layer->support_fills.collect_polylines(lines);
                    for (const auto &[extruder, fills] : layer->interface_by_extruder)
                        fills.collect_polylines(lines);
                }
                if (!intersection_pl(lines, local).empty())
                    return true;
            }
        }
    return false;
}

ObjectTowerPlan Print::plan_object_towers() const
{
    ObjectTowerPlan plan;
    if (!this->object_tower_mode())
        return plan;

    struct Copy
    {
        const PrintObject   *object   = nullptr;
        const PrintInstance *instance = nullptr;
        Polygon              hull;
        // Set when a tower is placed beside it.
        Polygon              tower;
    };
    // Every printed copy, in model list order (object, then instance): the order towers are handed out in.
    std::vector<Copy> copies;
    for (const ModelObject *model_object : m_model.objects)
        for (const ModelInstance *model_instance : model_object->instances)
            for (const PrintObject *object : m_objects)
                for (const PrintInstance &instance : object->instances())
                    if (instance.model_instance == model_instance)
                        copies.push_back({ object, &instance, object_tower_copy_hull(*object, instance), {} });

    // The filaments a copy's object prints with, from the model (before slicing there is no tool ordering).
    const auto   num_physical  = (unsigned int) m_config.filament_diameter.size();
    const auto   num_filaments = (unsigned int) m_mixed_filament_mgr.total_filaments(num_physical);
    auto object_filaments = [&](const PrintObject &object) {
        std::vector<unsigned int> filaments;
        for (const PrintRegion &region : object.all_regions())
            region.collect_object_printing_extruders(*this, filaments);
        append_model_object_extruders(*object.model_object(), filaments);
        if (object.has_support_material()) {
            append_support_extruders(object.config(), num_filaments, filaments);
            // Support groups: a group's own interface filament changes tools on this copy too.
            append(filaments, object.support_group_interface_extruders_in_range(num_filaments));
        }
        // Orca #17655: the chosen brim filament changes tools on the object's first layer too.
        if (const int brim_filament = object.config().brim_filament_id.value;
            brim_filament > 0 && unsigned(brim_filament) <= num_physical && object.has_brim())
            filaments.push_back(unsigned(brim_filament - 1));
        sort_remove_duplicates(filaments);
        m_mixed_filament_mgr.expand_0based_extruder_ids(filaments, num_physical);
        sort_remove_duplicates(filaments);
        return filaments;
    };

    const Vec3d   origin3  = this->get_plate_origin();
    const Point   origin(scale_(origin3.x()), scale_(origin3.y()));
    Polygon       bed;
    bed.points = get_bed_shape(m_config);
    bed.translate(origin);
    Polygons excluded = get_bed_excluded_area(m_config);
    for (Polygon &p : excluded)
        p.translate(origin);
    const ExtruderAreas areas = translate_extruder_areas(this->get_extruder_areas(), Vec2d(origin3.x(), origin3.y()));
    const float   unit_distance = object_tower_unit_distance(*this);
    // Room between a tower and its own copy: the side scrape's reach and a little air, as the plate tower keeps by layer.
    // The copy's own brim, or its supports or raft, and per-object skirt stand between the two as well.
    const double  skirt_gap = double(std::get<0>(this->object_skirt_offset()));
    auto foot_of = [](const PrintObject &object) {
        const PrintObjectConfig &config = object.config();
        const double brim = config.brim_type.value != btNoBrim ? std::max(0., config.brim_width.value) : 0.;
        return std::max(brim, object_support_reach(object.has_support(), object.has_raft(),
                                                   is_tree(config.support_type.value) ? 0. : config.support_expansion.value,
                                                   config.raft_expansion.value, config.raft_first_layer_expansion.value));
    };
    auto own_gap_of = [&](const PrintObject &object) -> coord_t {
        return scale_(std::max(3., prime_tower_side_scrape_margin(m_config) + 2.) + foot_of(object) + skirt_gap);
    };
    const coord_t step      = scale_(5.);
    // The rod rule (see clear_at): whether a copy reaches above the rod, and whether `tall` (a copy, with its placed
    // tower or with `tall_tower`) needs the copy grown as `other_unit` printed before it: its Y band (the copy and tower
    // above the rod) overlaps that unit's Y extent grown by the clearance, with the validator's 0.1 mm tolerance.
    const double rod_height = scale_(m_config.extruder_clearance_height_to_rod.value);
    auto copy_tall = [&](size_t i) { return copies[i].object->print_z_max() > rod_height; };
    auto rod_needs_first = [&](const Polygon &other_unit, const Copy &tall, const Polygon *tall_tower = nullptr) {
        BoundingBox band = get_extents(tall.hull);
        if (tall_tower != nullptr)
            band.merge(get_extents(*tall_tower));
        else if (!tall.tower.empty())
            band.merge(get_extents(tall.tower));
        const BoundingBox other = get_extents(other_unit);
        const coord_t     tol   = scaled<coord_t>(0.1);
        const coord_t     lo    = std::max(band.min.y() + tol, other.min.y() - coord_t(unit_distance));
        const coord_t     hi    = std::min(band.max.y() - tol, other.max.y() + coord_t(unit_distance));
        return hi - lo > 0;
    };

    // The skirt goes round the towers too (make_skirt_brim_groups()): the combined one round everything, one per object
    // round a tower it would run into. How far past `tower` it then reaches; the bed is convex, so it stays on it when it
    // does round every part of its group.
    const bool                skirt = m_config.skirt_loops.value > 0 && (this->has_skirt() || this->has_infinite_skirt());
    const Flow                skirt_line = skirt ? this->skirt_flow() : Flow();
    std::vector<double>       skirt_e_per_mm;
    if (skirt && m_config.min_skirt_length.value > 0) {
        PrintConfig config = m_config; // Extruder takes a mutable one
        for (unsigned int filament : this->extruders())
            skirt_e_per_mm.push_back(Extruder(filament, &config, config.single_extruder_multi_material).e_per_mm(skirt_line.mm3_per_mm()));
    }
    auto skirt_reach_of = [&](size_t idx, const Polygon &tower) {
        if (!skirt)
            return 0.;
        const double spacing = skirt_line.spacing();
        const double reach   = m_config.skirt_distance.value + m_config.skirt_loops.value * spacing;
        Points       round   = tower.points;
        bool         joined  = m_config.skirt_type.value != stPerObject;
        for (size_t i = 0; i < copies.size(); ++i) {
            const Polygon unit = i == idx ? copies[i].hull : object_tower_unit(copies[i].hull, copies[i].tower);
            if (m_config.skirt_type.value == stPerObject) {
                if (intersection(offset(unit, float(scale_(foot_of(*copies[i].object) + reach)), jtRound, scale_(0.1)), Polygons{ tower }).empty())
                    continue;
                joined = true;
            }
            append(round, unit.points);
        }
        if (!joined)
            return 0.;
        if (skirt_e_per_mm.empty())
            return reach;
        // The minimum length adds loops, as make_skirt_brim_groups() does.
        const double        length = unscale<double>(Geometry::convex_hull(round).length());
        std::vector<double> extruded(skirt_e_per_mm.size(), 0.);
        double              distance = m_config.skirt_distance.value - 0.5 * spacing;
        constexpr int       max_loops = 1000;
        for (int left = m_config.skirt_loops.value, filament = 0, loops = 0; left > 0 && loops < max_loops; --left, ++loops) {
            distance += spacing;
            extruded[filament] += (length + 2. * PI * distance) * skirt_e_per_mm[filament];
            if (extruded[filament] < m_config.min_skirt_length.value) {
                if (left == 1)
                    ++left;
            } else if (size_t(filament) + 1 < extruded.size())
                ++filament;
        }
        return distance + 0.5 * spacing;
    };

    for (size_t idx = 0; idx < copies.size(); ++idx) {
        Copy &copy = copies[idx];
        // PR 5, D13: an object the user took out (object setting) gets no tower and does not count toward the cap.
        if (!copy.object->config().object_prime_tower.value)
            continue;
        const std::vector<unsigned int> filaments = object_filaments(*copy.object);
        if (filaments.size() < 2)
            continue;
        const std::string name = copy.instance->model_instance->get_object()->name;
        if (plan.towers.size() >= ObjectTowerPlan::max_object_towers) {
            plan.warnings.push_back((boost::format(L("%1% prints without a prime tower: at most %2% prime towers are made per plate.")) % name %
                                     ObjectTowerPlan::max_object_towers).str());
            continue;
        }
        ObjectTowerPlacement placement;
        placement.instance = copy.instance;
        const coord_t own_gap = own_gap_of(*copy.object);
        const double height = unscale<double>(copy.object->size().z());
        const WipeTowerFootprint footprint = estimate_wipe_tower_footprint(m_config, this->wipe_tower_type(), filaments,
                                                                           copy.object->config().layer_height.value, height, false);
        placement.width      = footprint.width;
        placement.depth      = footprint.depth;
        placement.brim_width = footprint.brim_width;
        placement.height     = height;
        // The outline relative to its anchor (brim included).
        const Polygon     local  = placed_wipe_tower_footprint(m_config, footprint, Vec2d::Zero());
        const BoundingBox tb     = get_extents(local);
        const BoundingBox cb     = get_extents(copy.hull);
        placement.copy_center    = unscale(cb.center()) - Vec2d(origin3.x(), origin3.y());
        // Candidate anchors (bed coordinates, scaled): right, left, behind, in front of the copy, each slid along that
        // side in 5 mm steps from its middle outwards, as far as the tower still runs at least 5 mm alongside the copy
        // (a tower wider than a small copy, or a copy at the bed's edge, needs to overhang its side).
        const coord_t      along = scale_(5.);
        std::vector<Point> anchors;
        auto slide = [&](coord_t lo, coord_t hi) {
            std::vector<coord_t> out;
            if (hi < lo) {
                out.push_back((lo + hi) / 2);
                return out;
            }
            const coord_t mid = (lo + hi) / 2;
            out.push_back(mid);
            for (coord_t d = step; mid - d >= lo || mid + d <= hi; d += step) {
                if (mid + d <= hi) out.push_back(mid + d);
                if (mid - d >= lo) out.push_back(mid - d);
            }
            return out;
        };
        const coord_t y_lo = cb.min.y() - tb.max.y() + along, y_hi = cb.max.y() - tb.min.y() - along;
        const coord_t x_lo = cb.min.x() - tb.max.x() + along, x_hi = cb.max.x() - tb.min.x() - along;
        for (coord_t y : slide(y_lo, y_hi))
            anchors.emplace_back(cb.max.x() + own_gap - tb.min.x(), y);
        for (coord_t y : slide(y_lo, y_hi))
            anchors.emplace_back(cb.min.x() - own_gap - tb.max.x(), y);
        for (coord_t x : slide(x_lo, x_hi))
            anchors.emplace_back(x, cb.max.y() + own_gap - tb.min.y());
        for (coord_t x : slide(x_lo, x_hi))
            anchors.emplace_back(x, cb.min.y() - own_gap - tb.max.y());

        // Whether a tower anchored there is clear (on the bed, off the exclusions, within reach, its gap to its own copy
        // and the unit clear of every other unit); score: the distance to the nearest other unit.
        // Set when a spot clear in X/Y was refused for the rod rule alone (the notice then says so).
        bool rod_blocked = false;
        // Set when a spot clear in every other way was refused because the skirt round the tower would leave the bed.
        bool skirt_blocked = false;
        auto clear_at = [&](const Point &anchor, Polygon &tower, double &score) {
            tower = local;
            tower.translate(anchor);
            if (!diff(Polygons{ tower }, Polygons{ bed }).empty())
                return false;
            if (!intersection(excluded, Polygons{ tower }).empty())
                return false;
            if (areas.multi() && !areas.shared.empty() && !footprint_within(Polygons{ tower }, areas.shared, 0.1))
                return false;
            if (!intersection(offset(tower, float(own_gap) - float(scale_(0.1))), Polygons{ copy.hull }).empty())
                return false;
            const Polygon unit = object_tower_unit(copy.hull, tower);
            score              = std::numeric_limits<double>::max();
            for (size_t other = 0; other < copies.size(); ++other) {
                if (other == idx)
                    continue;
                const Polygon other_unit = object_tower_unit(copies[other].hull, copies[other].tower);
                if (object_tower_units_collide(unit, other_unit, unit_distance))
                    return false;
                // Prefer the side away from the other copies.
                const BoundingBox a = get_extents(tower), b = get_extents(other_unit);
                const double dx = std::max<double>(0., double(std::max(a.min.x() - b.max.x(), b.min.x() - a.max.x())));
                const double dy = std::max<double>(0., double(std::max(a.min.y() - b.max.y(), b.min.y() - a.max.y())));
                score = std::min(score, std::hypot(dx, dy));
            }
            // The rod rule of sequential_print_clearance_valid(): a copy reaching above extruder_clearance_height_to_rod
            // must print after every copy whose grown unit overlaps that tall part in Y. A tower is as tall as its copy
            // (the estimate), so a tower in front of or behind a tall copy widens that Y band. A tower that makes two
            // copies each need the other first has no print order: validate then refuses the plate ("too tall"), though
            // the tower is clear in X/Y (owner hand test 2026-11-27). Such a spot is not clear; another side may be.
            if (copy_tall(idx)) {
                const Polygon unit_x = object_tower_unit(copy.hull, tower);
                for (size_t other = 0; other < copies.size(); ++other)
                    if (other != idx && copy_tall(other) &&
                        rod_needs_first(unit_x, copies[other]) && rod_needs_first(object_tower_unit(copies[other].hull, copies[other].tower), copy, &tower)) {
                        rod_blocked = true;
                        return false;
                    }
            }
            if (const double reach = skirt_reach_of(idx, tower);
                reach > 0. && !diff(offset(tower, float(scale_(reach)), jtRound, scale_(0.1)), Polygons{ bed }).empty()) {
                skirt_blocked = true;
                return false;
            }
            return true;
        };

        // PR 5: a tower the user dragged stands at its offset from the copy's centre, if that is clear; otherwise it is
        // placed automatically, with a warning (design 2.5: never moved silently).
        const PrintObjectConfig &object_config = copy.object->config();
        const Vec2d drag_offset(object_config.prime_tower_offset_x.value, object_config.prime_tower_offset_y.value);
        if (std::abs(drag_offset.x()) > EPSILON || std::abs(drag_offset.y()) > EPSILON) {
            const Point anchor = cb.center() + Point::new_scale(drag_offset.x(), drag_offset.y());
            Polygon     tower;
            double      score = 0.;
            if (clear_at(anchor, tower, score)) {
                placement.placed      = true;
                placement.from_offset = true;
                placement.outline     = tower;
                placement.pos         = unscale(anchor) - Vec2d(origin3.x(), origin3.y());
            } else {
                placement.offset_rejected = true;
                placement.requested_pos   = unscale(anchor) - Vec2d(origin3.x(), origin3.y());
                plan.warnings.push_back((boost::format(L("The prime tower of %1% is not clear where it was moved to (off the bed, too "
                                                         "close to an object, or outside what every nozzle reaches), so it is placed "
                                                         "automatically.")) % name).str());
            }
        }

        double best_score = -1.;
        for (size_t i = 0; i < anchors.size() && !placement.from_offset; ++i) {
            const Point &anchor = anchors[i];
            Polygon      tower;
            double       score = 0.;
            if (!clear_at(anchor, tower, score))
                continue;
            if (score > best_score + scale_(0.5)) {
                best_score         = score;
                placement.placed   = true;
                placement.outline  = tower;
                placement.pos      = unscale(anchor) - Vec2d(origin3.x(), origin3.y());
            }
        }
        if (placement.placed) {
            placement.skirt_reach = skirt_reach_of(idx, placement.outline);
            copy.tower            = placement.outline;
        } else
            plan.warnings.push_back(skirt_blocked ?
                (boost::format(L("%1% prints without a prime tower: the skirt around the tower would leave the plate. Move the object away from the edge, or turn off the skirt.")) % name).str() :
                rod_blocked ?
                (boost::format(L("%1% prints without a prime tower: there is no room for one beside it that keeps a print order (the object is taller than the X rod clearance, and a tower in front of or behind it would reach the other objects). Move the objects apart in Y, or drag its tower beside it.")) % name).str() :
                (boost::format(L("%1% prints without a prime tower: there is no room for one beside it.")) % name).str());
        plan.towers.push_back(std::move(placement));
    }
    return plan;
}

std::string Print::object_towers_signature() const
{
    if (!this->object_tower_mode())
        return {};
    std::ostringstream out;
    const ObjectTowerPlan plan = this->plan_object_towers();
    for (const ObjectTowerPlacement &t : plan.towers)
        out << t.instance << ':' << t.placed << ':' << t.pos.x() << ',' << t.pos.y() << ';';
    for (const ByObjectBlock &block : m_by_object_plan.blocks)
        out << block.instance << '>' << block.ordering << '/' << block.first_extruder << '/' << block.last_extruder << ';';
    for (const auto &[filament, delta] : m_printed_temperature_deltas.plate)
        out << 't' << filament << ':' << delta << ';';
    // The towers are made with the filaments' temperatures, and with those of the object they stand beside.
    if (!this->object_temperature_deltas().by_object.empty())
        for (const PrintObject *object : m_objects) {
            const ObjectFilamentOverrideValues values = resolve_object_filament_overrides(object->config());
            for (unsigned int f : this->object_temperature_deltas().by_object)
                out << 'o' << f << ':' << values.temperature_delta_for(f) << ';';
        }
    return out.str();
}

void Print::make_object_wipe_towers()
{
    m_object_wipe_towers.clear();
    m_object_tower_statistics.clear();
    m_object_towers_signature = this->object_towers_signature();

    std::vector<std::string> notices;
    if (this->object_towers_requested()) {
        if (const std::string reason = this->object_towers_unsupported_reason(); !reason.empty())
            notices.push_back(reason);
    }

    if (this->object_tower_mode()) {
        const ObjectTowerPlan plan = this->plan_object_towers();
        append(notices, plan.warnings);
        const float   unit_distance = object_tower_unit_distance(*this);
        const Vec3d   origin3       = this->get_plate_origin();
        const Point   origin(scale_(origin3.x()), scale_(origin3.y()));
        // The copies as clearance units (with the planned towers), for the one re-check of a tower that came out larger.
        std::vector<std::pair<const PrintInstance *, Polygon>> units;
        for (const PrintObject *object : m_objects)
            for (const PrintInstance &instance : object->instances()) {
                const ObjectTowerPlacement *t = plan.find(&instance);
                units.emplace_back(&instance, object_tower_unit(object_tower_copy_hull(*object, instance),
                                                                t != nullptr && t->placed ? t->outline : Polygon()));
            }
        Polygon bed;
        bed.points = get_bed_shape(m_config);
        bed.translate(origin);

        // In print order, so the towers are listed as they print.
        for (const ByObjectBlock &block : m_by_object_plan.blocks) {
            const ObjectTowerPlacement *placement = plan.find(block.instance);
            if (placement == nullptr || !placement->placed || block.ordering < 0)
                continue;
            const std::string name  = block.instance->model_instance->get_object()->name;
            auto              tower = std::make_unique<ObjectWipeTower>();
            tower->instance         = block.instance;
            tower->pos              = placement->pos;
            tower->tool_ordering    = std::make_unique<ToolOrdering>();
            tower->data.reset(new WipeTowerData(*tower->tool_ordering));
            try {
                this->_make_wipe_tower(*tower->data, tower->walls, block.instance, placement->pos);
            } catch (const Slic3r::SlicingError &e) {
                notices.push_back((boost::format(L("%1% prints without a prime tower: %2%")) % name % e.what()).str());
                continue;
            }
            // A copy whose block changes no filament gets no tower (and needs none).
            if (tower->data->tool_changes.empty())
                continue;
            // The tower generated larger than the estimate it was placed with: test it once more, as generated.
            Polygon standing = placement->outline;
            if (tower->data->wipe_tower_mesh_data.has_value() && !tower->data->wipe_tower_mesh_data->bottom.empty()) {
                Polygon generated = tower->data->wipe_tower_mesh_data->bottom;
                generated.rotate(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value));
                generated.translate(Point(scale_(placement->pos.x()), scale_(placement->pos.y())) + origin);
                if (!diff(Polygons{ generated }, offset(placement->outline, float(scale_(0.5)))).empty()) {
                    const PrintObject &object = *block.instance->print_object;
                    const Polygon      unit   = object_tower_unit(object_tower_copy_hull(object, *block.instance), generated);
                    bool               clear  = diff(offset(generated, float(scale_(placement->skirt_reach)), jtRound, scale_(0.1)), Polygons{ bed }).empty() &&
                                                intersection(get_bed_excluded_area(m_config), Polygons{ generated }).empty();
                    for (const auto &[instance, other] : units)
                        if (clear && instance != block.instance && object_tower_units_collide(unit, other, unit_distance))
                            clear = false;
                    if (!clear) {
                        notices.push_back((boost::format(L("%1% prints without a prime tower: the tower came out larger than planned and "
                                                           "would be too close to other objects.")) % name).str());
                        continue;
                    }
                }
                standing = std::move(generated);
            }
            // The place was chosen before the supports were known, from how far the settings let them reach. It stays: the
            // print order was checked with it.
            if (support_in_object_tower(m_objects, standing, tower->data->brim_width)) {
                notices.push_back((boost::format(L("%1% prints without a prime tower: supports or a raft stand in its place. "
                                                   "Drag the tower farther away from the object.")) % name).str());
                continue;
            }
            m_object_wipe_towers.push_back(std::move(tower));
        }

        // Said only where the option would have left layers out.
        if (wipe_tower_sparse_layers_skipped(m_config) &&
            std::any_of(m_object_wipe_towers.begin(), m_object_wipe_towers.end(), [](const std::unique_ptr<ObjectWipeTower> &tower) {
                const auto &layers = tower->data->tool_changes;
                return std::any_of(layers.begin(), layers.end(), wipe_tower_layer_is_sparse);
            }))
            // TRN "No sparse layers" and "Prime tower per object" are the names of settings.
            notices.push_back(L("\"No sparse layers\" is not used with \"Prime tower per object\": the towers print on every layer. "
                                "The toolhead would hit the object beside a lower tower."));

        // The plate statistics: the towers' used filament and tool changes summed.
        if (!m_object_wipe_towers.empty()) {
            m_object_tower_statistics.used_filament.assign(m_config.filament_diameter.size(), 0.f);
            for (const std::unique_ptr<ObjectWipeTower> &tower : m_object_wipe_towers) {
                const WipeTowerData &data = *tower->data;
                for (size_t i = 0; i < data.used_filament.size() && i < m_object_tower_statistics.used_filament.size(); ++i)
                    m_object_tower_statistics.used_filament[i] += data.used_filament[i];
            }
            // Every tool change of the print (total_toolchanges, the M73 countdown): in the blocks, on a tower or not, and
            // on entering a block, in print order.
            int          changes = 0;
            unsigned int loaded  = (unsigned int) -1;
            for (const ByObjectBlock &block : m_by_object_plan.blocks) {
                if (block.ordering < 0)
                    continue;
                for (const LayerTools &lt : m_by_object_plan.orderings[size_t(block.ordering)].tool_ordering.layer_tools())
                    for (unsigned int filament : lt.extruders) {
                        if (loaded != (unsigned int) -1 && filament != loaded)
                            ++changes;
                        loaded = filament;
                    }
            }
            m_object_tower_statistics.number_of_toolchanges = changes;
        }
    }
    if (!notices.empty()) {
        std::string text;
        for (const std::string &notice : notices)
            text += (text.empty() ? "" : "\n") + notice;
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, text, PrintStateBase::SlicingObjectPrimeTower);
    }
}

// Wipe tower support.
bool Print::has_wipe_tower() const
{
    // Per-object prime towers: the plate has no plate tower, as when normalize_fdm_2 turned the tower off for it.
    if (this->object_towers_requested())
        return false;
    if (m_config.enable_prime_tower.value == true) {
        // Edge (consistent layer time PR 4): the single-filament time tower needs one on every layer, as smooth
        // timelapse does.
        if (enable_timelapse_print() || this->consistent_layer_time_tower())
            return true;

        return !m_config.spiral_mode.value && m_config.filament_diameter.values.size() > 1;
    }
    return false;
}

const WipeTowerData &Print::wipe_tower_data(size_t filaments_cnt) const
{
    // Until the tower is generated, size it with the estimate the GUI/CLI placement uses, so
    // validation cannot reject a position the clamp just accepted.
    if (is_step_done(psWipeTower) || filaments_cnt == 0)
        return m_wipe_tower_data;

    const WipeTowerFootprint footprint = this->estimate_plate_wipe_tower_footprint();
    if (footprint.height < EPSILON)
        return m_wipe_tower_data;
    WipeTowerData &data = const_cast<Print *>(this)->m_wipe_tower_data;
    data.depth      = float(footprint.depth);
    data.width      = float(footprint.width);
    data.brim_width = float(footprint.brim_width);
    return m_wipe_tower_data;
}

// The print_z of the layers generate_object_layers() makes from a layer height profile (it returns each layer's bottom and
// top; the layers start above the raft).
static std::vector<double> layer_zs_from_profile(const SlicingParameters &slicing_params, const std::vector<coordf_t> &profile, bool precise_z_height)
{
    std::vector<double> zs;
    if (profile.empty())
        return zs;
    const std::vector<coordf_t> series = generate_object_layers(slicing_params, profile, precise_z_height);
    zs.reserve(series.size() / 2);
    for (size_t i = 1; i < series.size(); i += 2)
        zs.emplace_back(slicing_params.object_print_z_min + series[i]);
    return zs;
}

Vec3d planned_shrinkage_compensation(const DynamicPrintConfig &full_config, const std::vector<unsigned int> &filaments)
{
    const auto *xy = full_config.option<ConfigOptionPercents>("filament_shrink");
    const auto *z  = full_config.option<ConfigOptionPercents>("filament_shrinkage_compensation_z");
    if (xy == nullptr || z == nullptr || xy->values.empty() || z->values.empty())
        return Vec3d::Ones();
    std::vector<unsigned int> ids = filaments;
    if (ids.empty())
        for (unsigned int i = 0; i < unsigned(xy->values.size()); ++i)
            ids.push_back(i);
    // Print::update_shrinkage_compensation(): the compensation of the filaments printed when they all agree.
    const unsigned int first = ids.front();
    for (unsigned int id : ids)
        if (xy->get_at(id) != xy->get_at(first) || z->get_at(id) != z->get_at(first))
            return Vec3d::Ones();
    const double xy_compensation = 100.0 / xy->get_at(first);
    const double z_compensation  = 100.0 / z->get_at(first);
    return { xy_compensation, xy_compensation, z_compensation };
}

PlannedObjectLayering planned_object_layering(const DynamicPrintConfig &full_config, const ModelObject &object,
                                              const std::vector<unsigned int> &filaments, bool with_profile)
{
    PlannedObjectLayering out;
    const bool custom = object.has_custom_layering();
    if ((!custom && !with_profile) || object.instances.empty())
        return out;
    // PrintObject::update_slicing_parameters(): the object's top as ModelObject::max_z() gives it (of the first instance; a
    // sunk object's part above the bed), and the plate's shrinkage compensation.
    const double object_max_z = object.max_z();
    if (object_max_z < EPSILON)
        return out;
    const SlicingParameters slicing_params = PrintObject::slicing_parameters(full_config, object, float(object_max_z),
                                                                             planned_shrinkage_compensation(full_config, filaments));
    std::vector<coordf_t>   profile;
    PrintObject::update_layer_height_profile(object, slicing_params, profile);
    if (custom) {
        bool precise_z_height = false;
        if (const ConfigOption *opt = object.config.option("precise_z_height"); opt != nullptr)
            precise_z_height = opt->getBool();
        else if (full_config.has("precise_z_height"))
            precise_z_height = full_config.opt_bool("precise_z_height");
        out.layer_zs = layer_zs_from_profile(slicing_params, profile, precise_z_height);
    }
    if (with_profile)
        out.profile = std::move(profile);
    return out;
}

std::vector<MixedLayeringObject> Print::mixed_layering_objects() const
{
    // The plater's estimate (PartPlate::estimate_wipe_tower_footprint()) takes the same inputs: each object's layer_height,
    // its height and its filaments from the model, read by append_object_plate_filament_ids() off the full config.
    // PR 3: an object with a variable layer height profile or height range modifiers also gives the layers it will print,
    // from the profile its slicing uses (the same calls as PrintObject::slice()).
    // Every object's profile once one has custom layering: mixed_layering_heights_differ() then makes the test
    // wipe_tower_mixed_layering() makes (objects_layering_differs()).
    const bool any_custom = std::any_of(m_objects.begin(), m_objects.end(),
                                        [](const PrintObject *object) { return object->model_object()->has_custom_layering(); });
    std::vector<MixedLayeringObject> objects;
    for (const PrintObject *object : m_objects) {
        objects.push_back({object->config().layer_height.value, unscale_(double(object->size().z())), {}, {}, {}});
        if (any_custom) {
            std::vector<coordf_t> profile;
            PrintObject::update_layer_height_profile(*object->model_object(), object->slicing_parameters(), profile, object);
            if (object->model_object()->has_custom_layering())
                objects.back().layer_zs = layer_zs_from_profile(object->slicing_parameters(), profile, object->config().precise_z_height.value);
            objects.back().profile = std::move(profile);
        }
    }
    if (! mixed_layering_heights_differ(objects))
        return objects;
    for (size_t i = 0; i < m_objects.size(); ++i) {
        std::vector<int> ids;
        append_object_plate_filament_ids(*m_objects[i]->model_object(), m_full_print_config, ids);
        for (int id : ids)
            if (id > 0)
                objects[i].filaments.push_back(unsigned(id - 1));
        sort_remove_duplicates(objects[i].filaments);
    }
    return objects;
}

std::vector<bool> Print::prime_tower_reach(const std::vector<int> *filament_map, const PrintConfig *config) const
{
    const ExtruderAreas areas = this->get_extruder_areas();
    if (!this->has_wipe_tower() || !areas.multi() || !areas.has_exclusive_regions())
        return {};
    const WipeTowerFootprint estimate = this->estimate_plate_wipe_tower_footprint(true, filament_map, config);
    const Polygons           tower    = prime_tower_outline(*this, estimate.width, estimate.depth, estimate.height, estimate.brim_width);
    if (tower.empty())
        return {};
    const Vec3d         origin = this->get_plate_origin();
    const ExtruderAreas world  = translate_extruder_areas(areas, Vec2d(origin(0), origin(1)));
    std::vector<bool>   reaches(areas.count());
    for (size_t e = 0; e < areas.count(); ++e)
        reaches[e] = footprint_within(tower, world.printable[e], 0.5);
    if (std::none_of(reaches.begin(), reaches.end(), [](bool r) { return r; }))
        return {};
    return reaches;
}

WipeTowerFootprint Print::estimate_plate_wipe_tower_footprint(bool shared_pass, const std::vector<int> *filament_map,
                                                              const PrintConfig *base) const
{
    if (base == nullptr)
        base = &m_config;
    std::optional<PrintConfig> mapped;
    if (filament_map != nullptr && *filament_map != base->filament_map.values) {
        mapped.emplace(*base);
        mapped->filament_map.values = *filament_map;
    }
    const PrintConfig &config = mapped ? *mapped : *base;
    double max_height   = 0.;
    double layer_height = std::numeric_limits<double>::max();
    for (const PrintObject *object : m_objects) {
        max_height   = std::max(max_height, unscale_(double(object->size().z())));
        layer_height = std::min(layer_height, object->config().layer_height.value);
    }
    if (max_height < EPSILON)
        return {};
    // Mixed layer heights with a prime tower (PR 2): the tower layers hold the tool changes of several object layers;
    // 1 on a plate whose objects share one layer height, which keeps the estimate as it was.
    const std::vector<MixedLayeringObject> objects_unshared = this->mixed_layering_objects();
    const double                           purge_factor     = mixed_layering_purge_factor(config, objects_unshared);
    const std::vector<unsigned int>        filaments    = this->extruders(true);
    WipeTowerFootprint footprint = estimate_wipe_tower_footprint(config, resolve_wipe_tower_type(config), filaments, layer_height, max_height,
                                                                 true, purge_factor);
    // Shared tool pass S3: the tower layers of the groups, when the slice is sure to make them all. The objects are tested
    // against the box above (PR 3's), the box ToolOrdering::plan_shared_pass() tests them against too.
    if (shared_pass && purge_factor > 1. && footprint.depth > EPSILON && config.mixed_layering_shared_pass.value) {
        const Vec3d   origin = this->get_plate_origin();
        const Polygon tower  = placed_wipe_tower_footprint(config, footprint,
                                                           this->plate_wipe_tower_position() + Vec2d(origin.x(), origin.y()));
        // Each instance's footprint on the plate (the frame of get_plate_origin() + wipe_tower_x / y; the model's convex
        // hull), and whether the object prints supports, a raft or support add-ons. Only here: plates of one layer height
        // never get this far.
        std::vector<MixedLayeringObject> objects = objects_unshared;
        for (size_t i = 0; i < m_objects.size() && i < objects.size(); ++i) {
            const ModelObject *model_object = m_objects[i]->model_object();
            for (const PrintInstance &instance : m_objects[i]->instances())
                if (Polygon hull = model_object->convex_hull_2d(instance.model_instance->get_matrix()); ! hull.empty())
                    objects[i].hulls.emplace_back(std::move(hull));
            objects[i].supports = m_objects[i]->uses_support_filament() || model_object->is_fdm_support_painted();
        }
        if (mixed_layering_shared_estimate(config, objects, this->is_BBL_printer(),
                                           ! this->model().get_curr_plate_custom_gcodes().gcodes.empty(), tower))
            footprint = estimate_wipe_tower_footprint(config, resolve_wipe_tower_type(config), filaments, layer_height, max_height, true,
                                                      mixed_layering_purge_factor(config, objects, true));
    }
    return footprint;
}

bool Print::consistent_layer_time_tower() const
{
    // Either tower type: the Bambu-style Type 1 (PR 4) and WipeTower2, Type 2 (PR 5). Not with per-object towers, and
    // not with sparse tower layers skipped or combined (the time tower needs every layer). One filament only (owner
    // 2026-12-17): on a multi-filament print the tower is the normal one. The rule is consistent_layer_time_tower_possible(),
    // which normalize_fdm_2 uses too; the filament count is taken last, so a print without the mode pays nothing.
    if (!consistent_layer_time_tower_requested(m_config) || !m_config.enable_prime_tower.value || this->object_towers_requested())
        return false;
    return consistent_layer_time_tower_possible(m_config, this->consistent_layer_time_filament_count());
}

std::vector<std::pair<float, float>> Print::consistent_layer_time_conditioning() const
{
    // Review #1528 (f): per layer height, the slowest outer wall printed there (every object and region with walls on
    // that layer), its speed read at the printing filament's process variant, as the G-code reads it.
    std::vector<std::pair<float, float>> conditioning;
    const std::vector<unsigned int>      filaments = this->object_extruders();
    const unsigned int                   filament  = filaments.empty() ? 0u : filaments.front();
    for (const PrintObject *object : m_objects)
        for (const Layer *layer : object->layers())
            for (const LayerRegion *layerm : layer->regions()) {
                if (layerm->perimeters.empty())
                    continue;
                const PrintRegion &region = layerm->region();
                const Flow   flow  = region.flow(*object, frExternalPerimeter, layer->height, layer->id() == 0);
                const double speed = get_value_at(m_config, region.config().outer_wall_speed, ConfigFlowDomain::Process, filament);
                if (speed > 0. && flow.mm3_per_mm() > 0.)
                    conditioning.emplace_back(float(layer->print_z), float(flow.mm3_per_mm() * speed));
            }
    return conditioning;
}

size_t Print::consistent_layer_time_filament_count() const
{
    // Print::extruders(true) without the wipe tower filament: extruders() reaches has_wipe_tower(), which asks
    // consistent_layer_time_tower(). The tower filament is only added when two are already in use, so "one filament"
    // reads the same as extruders(true).size() == 1 (normalize_fdm_2's count).
    if (m_print_mode.forced())
        return 1;
    std::vector<unsigned int> filaments = this->object_extruders();
    append(filaments, this->support_material_extruders());
    this->append_brim_filament_extruders(filaments);
    this->append_tool_change_extruders(filaments);
    sort_remove_duplicates(filaments);
    m_mixed_filament_mgr.expand_0based_extruder_ids(filaments, m_config.filament_diameter.size());
    sort_remove_duplicates(filaments);
    return filaments.size();
}

bool Print::enable_timelapse_print() const
{
    return m_config.timelapse_type.value == TimelapseType::tlSmooth;
}

// The Z of the tower layer the tower's own last active layer prints on, which is usually below the object's top layer.
// A layer that joined the tower layer below (a Precise Z sliver, or mixed layer heights) is above it by less than the
// minimum layer height or the finest object layer height; any other layer prints on its own print_z.
static coordf_t last_active_wipe_tower_layer_z(ToolOrdering &tool_ordering)
{
    for (auto it = tool_ordering.layer_tools().rbegin(); it != tool_ordering.layer_tools().rend(); ++it)
        if (it->has_wipe_tower && it->wipe_tower_partitions > 0)
            return it->wipe_tower_print_z > EPSILON ? it->wipe_tower_print_z : it->print_z;
    return tool_ordering.back().print_z;
}

static coordf_t last_active_wipe_tower_layer_height(ToolOrdering &tool_ordering)
{
    for (auto it = tool_ordering.layer_tools().rbegin(); it != tool_ordering.layer_tools().rend(); ++it)
        if (it->has_wipe_tower && it->wipe_tower_partitions > 0)
            return it->wipe_tower_layer_height;
    return tool_ordering.back().wipe_tower_layer_height;
}

Vec2d Print::plate_wipe_tower_position() const
{
    return Vec2d(m_config.wipe_tower_x.get_at(m_plate_index), m_config.wipe_tower_y.get_at(m_plate_index));
}

// Mixed first slab: whether some region or support of the plate prints a bed slab (LayerRegion::bed_slab(), a support
// slab reaching the bed), the same set GCode::_do_export() keys the first layer rules on.
static bool plate_has_bed_slab(const Print &print)
{
    for (const PrintObject *object : print.objects()) {
        if (! object->bed_slab_allowed())
            continue;
        for (const Layer *layer : object->layers())
            for (const LayerRegion *layerm : layer->regions())
                if (layerm->bed_slab())
                    return true;
        for (const SupportLayer *layer : object->support_layers())
            if (layer->id() > 0 && layer->base_slab_height > EPSILON && layer->print_z - layer->base_slab_height <= EPSILON)
                return true;
    }
    return false;
}

void Print::_make_wipe_tower(WipeTowerData &data, FakeWipeTower &walls, const PrintInstance *inst, const Vec2d &pos)
{
    // The plate tower (inst == nullptr) keeps everything it did before this took its data and position as parameters;
    // a per-object tower works on its own copy's object and leaves the plate's state alone.
    const bool   plate_tower  = inst == nullptr;
    PrintObject *tower_object = plate_tower ? (m_objects.empty() ? nullptr : m_objects.front()) : inst->print_object;
    // The objects the tower prints beside: every object for the plate tower, the copy's own object for a copy's tower.
    const PrintObjectPtrs tower_objects = plate_tower ? m_objects : PrintObjectPtrs{ tower_object };
    // Their layers by print_z: the plate's (GCode::collect_layers_to_print(print)), or the copy's own with its tower-only
    // layers merged in.
    auto tower_layers_to_print = [&]() -> std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> {
        if (plate_tower)
            return GCode::collect_layers_to_print(*this, &data.tool_ordering);
        std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> layers;
        for (const GCode::LayerToPrint &layer : GCode::collect_layers_to_print(*tower_object, true, &data))
            layers.emplace_back(layer.print_z(), std::vector<GCode::LayerToPrint>{ layer });
        return layers;
    };

    // Use the printer's G-code tag format so the processor can classify wipe tower filament usage.
    GCodeProcessor::s_IsBBLPrinter = is_BBL_printer();
    // EdgeSlicer: the tower heats each filament to its temperature; a support interface temperature
    // (support_interface_temperatures) replaces the filament's own there too. The copy is taken where the
    // tower reads it (m_config itself when none is set).
    PrintConfig tower_temperature_storage;

    data.clear();

    // Get wiping matrix to get number of extruders and convert vector<double> to vector<float>:
    std::vector<float> flush_matrix(cast<float>(m_config.flush_volumes_matrix.values));

    // BBS
    unsigned int number_of_extruders = (unsigned int)(sqrt(flush_matrix.size()) + EPSILON);
    // Extract purging volumes for each extruder pair:
    std::vector<std::vector<float>> wipe_volumes;
    for (unsigned int i = 0; i<number_of_extruders; ++i)
        wipe_volumes.push_back(std::vector<float>(flush_matrix.begin()+i*number_of_extruders, flush_matrix.begin()+(i+1)*number_of_extruders));
    // U1 multiACE: a plate with more filaments than its square flush matrix has rows (the CLI keeps the 4 x 4 default when
    // no colours are given; a project saved before filaments were added) printed tools past the matrix: the tower was set up
    // for that many tools only and read past its filament table (a crash with T4+ on a U1). Grow the matrix to the filament
    // count; a missing pair takes the largest volume the matrix has (Type 2 tool changers replace it with prime_volume below).
    // A matrix with a row per filament, and Bambu Studio's one matrix per nozzle, are left as they are.
    if (const unsigned int filament_count = (unsigned int) std::max(m_config.filament_diameter.size(), m_config.filament_colour.size());
        filament_count > number_of_extruders && !flush_matrix_layout(flush_matrix.size(), m_config.nozzle_diameter.size()).per_nozzle()) {
        float fill = 0.f;
        for (const std::vector<float> &row : wipe_volumes)
            for (float v : row)
                fill = std::max(fill, v);
        if (fill <= 0.f)
            fill = float(m_config.prime_volume.value);
        BOOST_LOG_TRIVIAL(warning) << "Wipe tower: flush_volumes_matrix has " << number_of_extruders << " rows for " << filament_count
                                   << " filaments; the missing pairs use " << fill << " mm3";
        for (std::vector<float> &row : wipe_volumes)
            row.resize(filament_count, fill);
        for (unsigned int i = number_of_extruders; i < filament_count; ++i) {
            wipe_volumes.emplace_back(filament_count, fill);
            wipe_volumes.back()[i] = 0.f;
        }
        number_of_extruders = filament_count;
    }

    // Orca #12781: the tower generator follows wipe_tower_type (always Type1 on Bambu Lab printers).
    const bool bUseWipeTower2 = this->wipe_tower_type() == WipeTowerType::Type2;
    // Orca: itertate over wipe_volumes and change the non-zero values to the prime_volume
    if ((!m_config.purge_in_prime_tower || !m_config.single_extruder_multi_material) && bUseWipeTower2) {
        for (unsigned int i = 0; i < number_of_extruders; ++i) {
            for (unsigned int j = 0; j < number_of_extruders; ++j) {
                if (wipe_volumes[i][j] > 0) {
                    wipe_volumes[i][j] = m_config.prime_volume;
                }
            }
        }
    }

    // The filament loaded when the tower's first layer starts (the plate tower: the ordering's first).
    unsigned int loaded_extruder = (unsigned int) -1;
    if (plate_tower) {
        // Let the ToolOrdering class know there will be initial priming extrusions at the start of the print.
        // Shared tool pass (S2): with mixed_layering_shared_pass on, the layers are grouped when that saves tool changes;
        // the tower plans and the G-code export prints the grouped layers.
        data.tool_ordering = ToolOrdering(*this, (unsigned int) -1, bUseWipeTower2, true);
    } else {
        // A copy's tower plans from the ordering the copy prints with: its block's chained ordering in the by-object
        // plan (the one the export prints it with), or the copy's own ordering when the plate has no plan.
        const ByObjectBlock *block = nullptr;
        for (const ByObjectBlock &b : m_by_object_plan.blocks)
            if (b.instance == inst) {
                block = &b;
                break;
            }
        if (block != nullptr) {
            if (block->ordering < 0)
                // The copy prints nothing.
                return;
            data.tool_ordering = m_by_object_plan.orderings[size_t(block->ordering)].tool_ordering;
            // The first block starts with the start G-code's filament, which its ordering need not start with
            // (ByObjectBlock::loaded_extruder); the export's first layer starts with it, so the tower does too.
            loaded_extruder = block->loaded_extruder;
        } else
            data.tool_ordering = ToolOrdering(*tower_object, (unsigned int) -1, bUseWipeTower2);
    }

    // A project with one flush matrix per nozzle (Bambu Studio's 2 x N x N on an H2D / H2C): a change flushes by the
    // matrix of the nozzle the new filament prints from, by the filament_map the tool ordering above has just
    // grouped, not by the one floor(sqrt) square read above. A single matrix keeps that square.
    if (flush_matrix_layout(flush_matrix.size(), m_config.nozzle_diameter.size()).per_nozzle()) {
        wipe_volumes = flush_matrix_for_changes(m_config.flush_volumes_matrix.values, m_config.nozzle_diameter.size(),
                                                m_config.filament_map.values);
        if ((!m_config.purge_in_prime_tower || !m_config.single_extruder_multi_material) && bUseWipeTower2)
            for (std::vector<float> &row : wipe_volumes)
                for (float &volume : row)
                    if (volume > 0)
                        volume = m_config.prime_volume;
    }

    if (!data.tool_ordering.has_wipe_tower())
        // Don't generate any wipe tower.
        return;

    // Orca: validate() leaves the layering unchecked when only the support could change filaments, since
    // it cannot know before slicing whether there is any support. Now that there are tool changes, check it.
    // A copy's tower prints beside its own object only, on that object's layers: the plate-wide layering rule does not apply.
    if (plate_tower && ! this->wipe_tower_certain_before_slicing())
        if (StringObjectException error = this->validate_wipe_tower_layering(); ! error.string.empty())
            throw Slic3r::SlicingError(error.string, error.object ? error.object->id().id : 0);
    // Mixed layer heights v1 (D9): a Local-Z sublayer plan is a slicing result the pre-slice exclusion cannot see.
    if (plate_tower && data.tool_ordering.mixed_layering())
        for (const PrintObject *object : m_objects)
            if (! object->local_z_sublayer_plan().empty())
                throw Slic3r::SlicingError(L("The prime tower cannot yet print objects with different layer heights when the "
                                             "plate uses a mixed filament (Local-Z or mixed color sublayers). Give all "
                                             "objects the same layer height."),
                                           object->id().id);

    // Check whether there are any layers in m_tool_ordering, which are marked with has_wipe_tower,
    // they print neither object, nor support. These layers are above the raft and below the object, and they
    // shall be added to the support layers to be printed.
    // see https://github.com/prusa3d/PrusaSlicer/issues/607
    // Mixed first slab (owner 2026-12-03): whether the tower's first layer printed nothing before these were added.
    bool tower_first_layer_empty = false;
    {
        size_t idx_begin = size_t(-1);
        size_t idx_end   = data.tool_ordering.layer_tools().size();
        // Find the first wipe tower layer, which does not have a counterpart in an object or a support layer.
        for (size_t i = 0; i < idx_end; ++ i) {
            const LayerTools &lt = data.tool_ordering.layer_tools()[i];
            if (lt.has_wipe_tower && ! lt.has_object && ! lt.has_support) {
                idx_begin = i;
                break;
            }
        }
        tower_first_layer_empty = idx_begin == 0;
        if (idx_begin != size_t(-1) && plate_tower) {
            // Find the position in m_objects.first()->support_layers to insert these new support layers.
            double wipe_tower_new_layer_print_z_first = data.tool_ordering.layer_tools()[idx_begin].print_z;
            auto it_layer = tower_object->support_layers().begin();
            auto it_end   = tower_object->support_layers().end();
            for (; it_layer != it_end && (*it_layer)->print_z - EPSILON < wipe_tower_new_layer_print_z_first; ++ it_layer);
            // Find the stopper of the sequence of wipe tower layers, which do not have a counterpart in an object or a support layer.
            for (size_t i = idx_begin; i < idx_end; ++ i) {
                LayerTools &lt = const_cast<LayerTools&>(data.tool_ordering.layer_tools()[i]);
                if (! (lt.has_wipe_tower && ! lt.has_object && ! lt.has_support))
                    break;
                lt.has_support = true;
                // Insert the new support layer.
                double height    = lt.print_z - (i == 0 ? 0. : data.tool_ordering.layer_tools()[i-1].print_z);
                //FIXME the support layer ID is set to -1, as Vojtech hopes it is not being used anyway.
                it_layer = tower_object->insert_support_layer(it_layer, -1, 0, height, lt.print_z, lt.print_z - 0.5 * height);
                ++ it_layer;
            }
        } else if (idx_begin != size_t(-1)) {
            // A copy's tower keeps these layers to itself (data.virtual_support_layers): the object is shared by every
            // copy of it, and the other copies print no tower there. Same layers, same order, as the plate tower adds.
            for (size_t i = idx_begin; i < idx_end; ++ i) {
                LayerTools &lt = const_cast<LayerTools&>(data.tool_ordering.layer_tools()[i]);
                if (! (lt.has_wipe_tower && ! lt.has_object && ! lt.has_support))
                    break;
                lt.has_support = true;
                double height    = lt.print_z - (i == 0 ? 0. : data.tool_ordering.layer_tools()[i-1].print_z);
                data.virtual_support_layers.push_back(
                    tower_object->new_detached_support_layer(size_t(-1), 0, height, lt.print_z, lt.print_z - 0.5 * height));
            }
        }
    }
    this->throw_if_canceled();

    if (!bUseWipeTower2) {
        // in BBL machine, wipe tower is only use to prime extruder. So just use a global wipe volume.
        WipeTower wipe_tower(m_config, pos, m_origin, m_config.prime_volume,
                             loaded_extruder != (unsigned int) -1 ? loaded_extruder : data.tool_ordering.first_extruder(),
                             data.tool_ordering.empty() ? 0.f : data.tool_ordering.back().print_z);
        // Edge: a Type1 tower on a non-Bambu printer (wipe_tower_type override) must tag its G-code
        // the way the export's GCodeProcessor reads it (";TYPE:" rather than "; FEATURE: "), or the
        // preview and the statistics lose the tower. Bambu Lab printers keep the Bambu tags.
        wipe_tower.set_bbl_gcode_tags(is_BBL_printer());
        if (!plate_tower)
            wipe_tower.set_object_tower(m_config);
        // Edge (consistent layer time PR 4): the time tower, its loops ending at the part's outer-wall flow rate.
        if (this->consistent_layer_time_tower())
            wipe_tower.set_time_tower(m_config.consistent_layer_time_tower_loops.value, this->consistent_layer_time_conditioning());
        // Orca #10780 / #14685: the plate's per-layer nozzle grouping, for an extruder's last tower layer and its
        // printable height (extruder_printable_height).
        wipe_tower.set_nozzle_group_result(get_layered_nozzle_group_result());
        // Bambu Studio 2.9.1 prime_tower_acceleration: travels inside the tower go back to the travel
        // acceleration (an object setting in this fork, read like the G-code writer does).
        wipe_tower.set_travel_acceleration(get_value_at(m_config, m_default_object_config.travel_acceleration, ConfigFlowDomain::Process,
                                                        unsigned(data.tool_ordering.first_extruder())));
        // Bambu Studio 2.9.1 (Print.cpp:4220): the first tower layer purges at the process' initial_layer_flow_ratio,
        // which loads into bottom_solid_infill_flow_ratio here.
        wipe_tower.set_first_layer_flow_ratio(float(m_default_region_config.bottom_solid_infill_flow_ratio.value));

        // PR-C, the tower side of AdaptiveLayerMerge (Bambu Studio 2.9.1 Print.cpp:4214-4225): on a plate whose filaments print
        // through more than one nozzle diameter the tower is planned in merged slabs, each nozzle on the Z ladder its objects
        // are cut in. Each filament's window and band are the ones PrintObject::compute_adaptive_merge_groups() uses: the
        // per-nozzle clamp, widened where it allows a single band height (adaptive_ladder_height_range), the band size in it,
        // and the slab of a process chosen for a coarser nozzle (nozzle_process_band_size). Before set_extruder(): the
        // per-nozzle tower widths are read there. A single-diameter plate is left exactly as before.
        // Review #1072 (e), lead decision: only on the single-extruder rack (handle_hotend_as_extruder, H3C), the printer Bambu
        // Studio has its multi-diameter mode for. An H2D / X2D / H2C with unequal nozzles keeps the tower main prints.
        //
        // Owner 2026-12-02 (mixed first slab, option B): a non-rack printer runs the same slab tower when some nozzle prints a
        // bed slab, so that nozzle's first tower layer is a slab too (it never purges at a first layer too thin for it); its
        // first purge sits on the tower's first layer (#1072 (c)). Plates without a bed slab keep the tower main prints.
        // Re-review R3: Print::validate() leaves out its tower warning when the plate check expected a bed slab. Where slicing
        // then found none (a one layer part on the bed, a part thinner than its nozzle prints), the tower keeps main's
        // layout, so the warning is raised here instead.
        const bool mixed_tower = this->uses_multiple_nozzle_diameters() && tower_object != nullptr;
        // Owner hand test 2026-12-03 (plate 4, 7h9m slice): a plate whose first layer was raised for the coarse nozzle
        // (only it prints on the bed, Print::mixed_bed_first_layer()) runs the slab tower too. The main layout gave every
        // tool the finest nozzle's 0.25 mm structure width, so the 0.8 laid the tower's first layer, walls and sparse fill
        // in 0.25 mm lines; the slab tower lays each tool's lines at its own width (Bambu Studio's
        // filament_perimeter_width(tool)) on its own slab heights.
        const bool slab_tower  = mixed_tower && (hotend_as_extruder(m_config) || plate_has_bed_slab(*this) ||
                                                 m_mixed_bed_first_layer.raised());
        if (mixed_tower && ! slab_tower && inst == nullptr && m_mixed_bed_first_layer.bed_slab &&
            this->wipe_tower_type() != WipeTowerType::Type2) {
            std::vector<unsigned int> used_filaments;
            this->used_printing_filaments(used_filaments);
            const double height = m_default_object_config.layer_height.value;
            for (unsigned int filament : used_filaments) {
                const AdaptiveLayerHeightRange range = adaptive_layer_height_range_for_nozzle(m_config, filament + 1, used_filaments);
                if (range.max_height <= EPSILON || range.contains(height))
                    continue;
                // TRN %1% layer height, %2% filament number, %3% its nozzle size, %4%-%5% that nozzle's layer height range (mm).
                this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL,
                    Slic3r::format(_u8L("No nozzle got the thicker first slab the plate check expected, so the prime tower prints every "
                                        "filament at the layer height of %1% mm. Filament %2% prints with a %3% mm nozzle, whose layer "
                                        "height range is %4%-%5% mm. Its prime tower lines may be weak and the tower may lean or fall."),
                                   float_to_string_decimal_point(height), filament + 1,
                                   float_to_string_decimal_point(nozzle_diameter_for_filament(m_config, filament + 1)),
                                   float_to_string_decimal_point(range.min_height), float_to_string_decimal_point(range.max_height)),
                    PrintStateBase::SlicingObjectPrimeTower);
                break;
            }
        }
        if (slab_tower) {
            std::vector<unsigned int> used_filaments;
            this->used_printing_filaments(used_filaments);
            const double reference  = this->adaptive_merge_reference_nozzle();
            const double base       = tower_object->slicing_parameters().layer_height;
            std::vector<WipeTower::NozzleLadder> ladders(number_of_extruders);
            for (unsigned int filament = 0; filament < number_of_extruders; ++filament) {
                const double nozzle = nozzle_diameter_for_filament(m_config, filament + 1);
                if (nozzle <= EPSILON || reference <= EPSILON || base <= EPSILON)
                    continue;
                const AdaptiveLayerHeightRange range = adaptive_ladder_height_range(
                    adaptive_layer_height_range_for_nozzle(m_config, filament + 1, used_filaments), nozzle, reference, base);
                size_t band_size = adaptive_layer_band_size(nozzle, reference, base, range);
                if (nozzle > reference + EPSILON)
                    band_size = nozzle_process_band_size(nozzle_layer_height_for_filament(m_config, filament + 1), band_size, base,
                                                         range.min_height, range.max_height);
                ladders[filament] = { float(range.min_height), float(range.max_height), std::max<size_t>(1, band_size) };
            }
            wipe_tower.set_multi_diameter_print(float(base), std::move(ladders));
            // Bambu Studio set_foundation_required(): the first tower layer also prints object or support. Owner hand test
            // 2026-12-03 (plate 4): a first layer that only got the stand-in support layers added above prints nothing
            // real, so the tower does not keep a foundation at the plate's first layer height there: the loaded nozzle's
            // first tower layer is its slab, as its object's is. A plate printing anything on its first layer keeps it.
            wipe_tower.set_foundation_required(! data.tool_ordering.empty() && ! tower_first_layer_empty &&
                                               (data.tool_ordering.front().has_object ||
                                                data.tool_ordering.front().has_support));
        }

        // wipe_tower.set_retract();
        // wipe_tower.set_zhop();

        // Set the extruder & material properties at the wipe tower object.
        const PrintConfig &tower_temperature_config =
            this->config_with_object_temperatures(tower_temperature_storage, inst != nullptr ? inst->print_object : nullptr);
        for (size_t i = 0; i < number_of_extruders; ++i)
            wipe_tower.set_extruder(i, tower_temperature_config);

        // BBS: remove priming logic
        // data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>(
        //    wipe_tower.prime((float)this->skirt_first_layer_height(), data.tool_ordering.all_extruders(), false));

        // Lets go through the wipe tower layers and determine pairs of extruder changes for each
        // to pass to wipe_tower (so that it can use it for planning the layout of the tower)
        {
            // BBS: priming logic is removed, so get the initial extruder by first_extruder()
            unsigned int current_extruder_id = loaded_extruder != (unsigned int) -1 ? loaded_extruder : data.tool_ordering.first_extruder();
            // Local-Z (Subdivide Mix Layer) and mixed color sublayer passes print first on their layer and change
            // filament directly on a Type1 tower (WipeTowerIntegration::tool_change, local_z_unplanned). The layer's
            // tower changes then start from the filament the last pass left loaded, as GCode::process_layer()
            // starts its nominal order there; planning them from the filament the layer began with asked the tower
            // for a change the export never requested (append_tcr "unexpected toolchange", #937 hand test).
            // Flushing into objects / infill / support turns the passes off at export (the writer's phase b is not
            // aware of wiping extrusions), so such a plate keeps planning from the layer's first filament.
            std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> local_z_layers_to_print;
            if (std::any_of(tower_objects.begin(), tower_objects.end(),
                            [](const PrintObject *object) { return !object->local_z_sublayer_plan().empty(); }) &&
                std::none_of(tower_objects.begin(), tower_objects.end(), [](const PrintObject *object) {
                    return object->config().flush_into_infill || object->config().flush_into_objects ||
                           (object->config().flush_into_support && object->has_support_material());
                }))
                local_z_layers_to_print = tower_layers_to_print();
            size_t local_z_layers_to_print_idx = 0;
            // Bambu Studio 2.9.1 handle_hotend_as_extruder (H3C, Print.cpp _make_wipe_tower): every rack hotend keeps
            // its own filament, so a change only flushes when the target hotend holds another filament. Without
            // this every H3C change asked the firmware for the full filament-to-filament flush (M620.10 L / SYNC T)
            // into hotends that already held the next filament.
            MultiNozzleUtils::HotendFilamentTracker hotends(hotend_as_extruder(m_config), get_layered_nozzle_group_result());
            const auto nozzle_group = get_layered_nozzle_group_result();
            hotends.load(current_extruder_id, 0);
            // Bambu printers with two extruders (H2D / X2D / H2C; Bambu Studio's NozzleStatusRecorder, as in
            // LayeredNozzleGroupResult::estimate_seq_flush_weight): a nozzle keeps the last filament it held, so a
            // change onto another nozzle - the other extruder, or another nozzle of the H2C's rack - flushes from
            // THAT filament, and nothing when the nozzle is empty or already holds the next one. A change on one
            // nozzle keeps the flush from the outgoing filament. The nozzle is the grouping's (filament_nozzle_map),
            // or the extruder (filament_map) when the plate has no grouping. GCode's append_tcr writes this purge
            // (M620.10 L / flush_length) as it is.
            const bool                  flush_by_held_nozzle = !hotends.active() && is_BBL_printer() && m_config.nozzle_diameter.size() >= 2;
            std::map<int, int>          filament_in_nozzle;
            auto nozzle_of = [&](unsigned int filament_id, int layer_idx) -> int {
                if (nozzle_group)
                    return nozzle_group->get_nozzle_id(int(filament_id), layer_idx);
                const std::vector<int> &fm = m_config.filament_map.values;
                return filament_id < fm.size() && fm[filament_id] >= 1 ? fm[filament_id] - 1 : -1;
            };
            auto load_nozzle = [&](unsigned int filament_id, int layer_idx) {
                if (!flush_by_held_nozzle)
                    return;
                if (const int nozzle = nozzle_of(filament_id, layer_idx); nozzle >= 0)
                    filament_in_nozzle[nozzle] = int(filament_id);
            };
            load_nozzle(current_extruder_id, 0);
            // The extruder (0-based) a filament prints from, for the per-extruder fast flush multiplier.
            auto flush_extruder_of = [this](unsigned int filament_id) -> size_t {
                const std::vector<int> &fm = m_config.filament_map.values;
                return filament_id < fm.size() && fm[filament_id] >= 1 ? size_t(fm[filament_id] - 1) : 0;
            };
            // Edge (tests/design_tower_only_flush.md, PR 1 / PR 3): flush into the tower instead of the purge chute, on the
            // plate tower of an X1 / P1 printer (single nozzle; the change G-code flushes behind {if flush_length_N > 1}) or
            // an H2S (experimental; the firmware flushes M620.10 ... L[flush_length], which a purge of 0 sends as L0). The
            // tower purges prime + flush (D2); the chute keeps only what the tower does not lay (WipeTower::tool_change_new).
            // Per-object towers keep the chute (D7).
            const bool flush_into_tower = plate_tower && is_BBL_printer() && flush_into_prime_tower_active(m_config) &&
                                          !hotends.active() && !flush_by_held_nozzle;
            if (flush_into_tower) {
                std::vector<std::vector<float>> fallback = wipe_volumes;
                for (size_t to = 0; to < fallback.size(); ++to)
                    for (std::vector<float> &row : fallback)
                        if (to < row.size())
                            row[to] *= float(effective_flush_multiplier(m_config, flush_extruder_of(unsigned(to))));
                wipe_tower.set_flush_into_tower(std::move(fallback));
                data.flush_into_tower = true;
            }
            if (! plate_tower) {
                // A copy's block starts with what every nozzle held after the blocks before it (the by-object plan's
                // carry), not with empty nozzles: the first change onto another nozzle flushes from what that one holds.
                for (const ByObjectBlock &b : m_by_object_plan.blocks)
                    if (b.instance == inst) {
                        for (const auto &[nozzle, filament] : b.nozzle_status_before.get_nozzle_filament_map()) {
                            if (filament < 0)
                                continue;
                            if (flush_by_held_nozzle)
                                filament_in_nozzle[nozzle] = filament;
                            hotends.load(filament, 0);
                        }
                        break;
                    }
                hotends.load(current_extruder_id, 0);
                load_nozzle(current_extruder_id, 0);
            }
            for (auto &layer_tools : data.tool_ordering.layer_tools()) { // for all layers
                const int layer_idx = int(&layer_tools - &data.tool_ordering.front());
                if (!layer_tools.has_wipe_tower) {
                    for (const unsigned int filament_id : layer_tools.extruders) {
                        hotends.load(filament_id, layer_idx);
                        load_nozzle(filament_id, layer_idx);
                    }
                    continue;
                }
                bool first_layer = &layer_tools == &data.tool_ordering.front();
                const unsigned int layer_start_extruder_id = current_extruder_id;
                if (!local_z_layers_to_print.empty()) {
                    while (local_z_layers_to_print_idx + 1 < local_z_layers_to_print.size() &&
                           local_z_layers_to_print[local_z_layers_to_print_idx].first + EPSILON < layer_tools.print_z)
                        ++local_z_layers_to_print_idx;
                    if (local_z_layers_to_print_idx < local_z_layers_to_print.size() &&
                        std::abs(local_z_layers_to_print[local_z_layers_to_print_idx].first - layer_tools.print_z) <= EPSILON) {
                        const std::vector<LocalZWipeTowerToolchange> local_z_toolchanges =
                            collect_local_z_wipe_tower_toolchanges(*this, local_z_layers_to_print[local_z_layers_to_print_idx].second,
                                                                   int(current_extruder_id));
                        for (const LocalZWipeTowerToolchange &toolchange : local_z_toolchanges) {
                            hotends.load(toolchange.new_tool, layer_idx);
                            load_nozzle(toolchange.new_tool, layer_idx);
                        }
                        if (!local_z_toolchanges.empty())
                            current_extruder_id = local_z_toolchanges.back().new_tool;
                    }
                }
                wipe_tower.plan_toolchange((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height, current_extruder_id,
                                           current_extruder_id);
                if (current_extruder_id != layer_start_extruder_id)
                    wipe_tower.set_last_layer_start_tool(layer_start_extruder_id, current_extruder_id);

                // The order GCode::process_layer() prints the layer in: rotated to start with the loaded
                // extruder, unless Cyclic ordering or a custom sequence fixed it. Planning the plain
                // layer_tools.extruders here let a fixed order (which need not start with the loaded
                // extruder) disagree with the export, which then asked for tool changes in another
                // order, and more of them, than the tower had (H2C "Wipe tower generation failed").
                const std::vector<unsigned int> nominal_layer_extruders = layer_tools.nominal_extruder_order(int(current_extruder_id));
                for (const auto extruder_id : nominal_layer_extruders) {
                    // BBS: priming logic is removed, so no need to do toolchange for first extruder
                    if (/*(first_layer && extruder_id == data.tool_ordering.all_extruders().back()) || */ extruder_id !=
                        current_extruder_id) {
                        float volume_to_purge = wipe_volumes[current_extruder_id][extruder_id];
                        if (hotends.active()) {
                            // The hotend's own filament decides the flush (none when it already holds this one).
                            const int held = hotends.filament_in_hotend_of(extruder_id, layer_idx);
                            volume_to_purge = held < 0 || held == int(extruder_id) || size_t(held) >= wipe_volumes.size() ?
                                                  0.f :
                                                  wipe_volumes[size_t(held)][extruder_id];
                            hotends.load(extruder_id, layer_idx);
                        } else if (flush_by_held_nozzle) {
                            const int old_nozzle = nozzle_of(current_extruder_id, layer_idx);
                            const int new_nozzle = nozzle_of(extruder_id, layer_idx);
                            if (old_nozzle >= 0 && new_nozzle >= 0 && old_nozzle != new_nozzle) {
                                const auto it   = filament_in_nozzle.find(new_nozzle);
                                const int  held = it == filament_in_nozzle.end() ? -1 : it->second;
                                volume_to_purge = held < 0 || held == int(extruder_id) || size_t(held) >= wipe_volumes.size() ?
                                                      0.f :
                                                      wipe_volumes[size_t(held)][extruder_id];
                            }
                            load_nozzle(extruder_id, layer_idx);
                        }
                        // Bambu Studio Print.cpp:4303: Fast purge mode flushes by flush_multiplier_fast (per extruder).
                        volume_to_purge *= is_BBL_printer() ? effective_flush_multiplier(m_config, flush_extruder_of(extruder_id)) :
                                                              m_config.flush_multiplier.value;

                        // Not all of that can be used for infill purging:
                        // volume_to_purge -= (float)get_value_at(m_config, m_config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, extruder_id);

                        // try to assign some infills/objects for the wiping:
                        // Not for a copy's tower (design D9): the marking walks every object of the plate, and the other
                        // copies print in other blocks. Its whole flush goes to the tower.
                        if (plate_tower && (volume_to_purge > 0.f || !hotends.active())) {
                            const float flush = volume_to_purge;
                            volume_to_purge = layer_tools.wiping_extrusions().mark_wiping_extrusions(*this, current_extruder_id, extruder_id,
                                                                                                     volume_to_purge);
                            data.flush_into_print |= volume_to_purge < flush;
                        }

                        // add back the minimal amount toforce on the wipe tower:
                        // volume_to_purge += (float)get_value_at(m_config, m_config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, extruder_id);

                        // Bambu Studio 2.9.1 (is_need_ramming): a change onto another nozzle of a Bambu printer rams the
                        // outgoing filament on the tower first. The grouping says which nozzle and extruder each
                        // filament prints from on this layer; on hotend_as_extruder printers (H3C) every hotend
                        // counts as an extruder, as in Bambu Studio's own grouping there.
                        WipeTower::NozzleChangePlan nozzle_change;
                        if (is_BBL_printer() && nozzle_group) {
                            const int old_nozzle = nozzle_group->get_nozzle_id(int(current_extruder_id), layer_idx);
                            const int new_nozzle = nozzle_group->get_nozzle_id(int(extruder_id), layer_idx);
                            if (old_nozzle >= 0 && new_nozzle >= 0 &&
                                !nozzle_group->are_filaments_same_nozzle(int(current_extruder_id), int(extruder_id), layer_idx)) {
                                nozzle_change.need_ramming       = true;
                                nozzle_change.extruder_change    = hotend_as_extruder(m_config) ||
                                                                !nozzle_group->are_filaments_same_extruder(int(current_extruder_id), int(extruder_id), layer_idx);
                                nozzle_change.dynamic_nozzle_map = nozzle_group->is_support_dynamic_nozzle_map();
                                nozzle_change.old_nozzle         = old_nozzle;
                                nozzle_change.new_nozzle         = new_nozzle;
                                nozzle_change.old_extruder       = nozzle_group->get_extruder_id(int(current_extruder_id), layer_idx);
                                if (nozzle_change.old_extruder >= 0 && nozzle_change.old_extruder < int(m_config.physical_extruder_map.size()))
                                    nozzle_change.old_physical_extruder = m_config.physical_extruder_map.get_at(nozzle_change.old_extruder);
                            }
                        }
                        // request a toolchange at the wipe tower with at least volume_to_wipe purging amount
                        // Bambu Studio 2.9.1 / Orca #14800 prime each filament's own filament_prime_volume, or
                        // filament_prime_volume_nc after a hotend change on one extruder (H2C rack); 15 mm3 in saving
                        // mode. Edge: on Bambu Lab printers, whose filament presets carry them; others keep prime_volume.
                        float prime_volume = float(m_config.prime_volume);
                        if (is_BBL_printer()) {
                            prime_volume = WipeTower::bambu_prime_volume(m_config, extruder_id,
                                                                         nozzle_change.need_ramming && !nozzle_change.extruder_change);
                            // Orca #14685 (Bambu Studio, A2L): the filament change extrudes grab_length for its detection,
                            // which the flush can count.
                            const int grab_extruder = extruder_id < m_config.filament_map.values.size() ? m_config.filament_map.values[extruder_id] - 1 : 0;
                            if (grab_extruder >= 0 && size_t(grab_extruder) < m_config.grab_length.values.size())
                                volume_to_purge = std::max(0.f, volume_to_purge - float(m_config.grab_length.get_at(grab_extruder)) * 2.4f); // (1.75 / 2)^2 * PI
                        }
                        if (flush_into_tower && volume_to_purge > 0.f && !nozzle_change.need_ramming)
                            wipe_tower.plan_toolchange_flush((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height,
                                                             current_extruder_id, extruder_id, prime_volume, volume_to_purge, nozzle_change);
                        else
                            wipe_tower.plan_toolchange((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height,
                                                       current_extruder_id, extruder_id, prime_volume, volume_to_purge, nozzle_change);
                        current_extruder_id = extruder_id;
                    }
                }
                // A copy's tower marks no extrusions for flushing (above), so it has no order to fix: the pass walks
                // every object of the plate.
                if (plate_tower)
                    layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);

                // if enable timelapse, slice all layer
                // Edge (consistent layer time PR 4): so does the time tower.
                if (enable_timelapse_print() || consistent_layer_time_tower()) {
                    if (layer_tools.wipe_tower_partitions == 0)
                        wipe_tower.set_last_layer_extruder_fill(false);
                    continue;
                }

                if (&layer_tools == &data.tool_ordering.back() || (&layer_tools + 1)->wipe_tower_partitions == 0)
                    break;
            }
        }

        // Generate the wipe tower layers.
        data.tool_changes.reserve(data.tool_ordering.layer_tools().size());
        wipe_tower.generate(data.tool_changes);
        // A rib tower is placed by the box around its first-layer wall (the generator shifts its
        // output by the rib offset so that box starts at the tower position), which is also the
        // square the pre-slice estimate reserves for it: report that box, not the body.
        const Vec2f wt_footprint     = wipe_tower.get_footprint_size();
        data.depth      = wt_footprint.y();
        data.width      = wt_footprint.x();
        data.brim_width = wipe_tower.get_brim_width();
        // The Type1 (Bambu-style) tower ignores the cone wall option, exactly as the pre-slice
        // estimate (estimate_wipe_tower_first_layer_outline) does, so the two footprints agree.
        data.construct_mesh(wipe_tower.width(), wipe_tower.get_depth(), wipe_tower.get_height(), wipe_tower.get_brim_width(),
                                         wipe_tower.is_rib_wall(), wipe_tower.get_rib_width(), wipe_tower.get_rib_length(),
                                         m_config.wipe_tower_fillet_wall,
                                         0.f);
        if (wipe_tower.is_rib_wall() && ! wipe_tower.get_first_layer_wall().empty()) {
            // The printed first layer: the rib wall and the brim loops laid around it.
            Polygon bottom = wipe_tower.get_first_layer_wall();
            if (wipe_tower.get_brim_width() > EPSILON) {
                Polygons brimmed = offset(bottom, float(scale_(wipe_tower.get_brim_width())));
                if (! brimmed.empty())
                    bottom = brimmed.front();
            }
            data.wipe_tower_mesh_data->bottom = std::move(bottom);
        }

        // Unload the current filament over the purge tower.
        // BBL / Type1: Edge's WipeTowerIntegration::finalize() skips BBL printers, so this
        // final_purge never reaches G-code. Left on the pre-#15917 object-top path to keep
        // BBL G-code byte-identical to main. WipeTower2 (non-BBL) is the live path below.
        coordf_t layer_height = tower_object->config().layer_height.value;
        // Mixed layer heights: the first object's layer height says nothing about the tower's last layer, which follows
        // the finest object's grid, and the last print layer may have joined the tower layer below it.
        const bool mixed_layering   = plate_tower && data.tool_ordering.mixed_layering();
        const LayerTools &last_layer = data.tool_ordering.back();
        const coordf_t last_tower_z  = mixed_layering && last_layer.has_wipe_tower && last_layer.wipe_tower_print_z > EPSILON ?
                                           last_layer.wipe_tower_print_z : last_layer.print_z;
        if (mixed_layering)
            if (const coordf_t height = last_active_wipe_tower_layer_height(data.tool_ordering); height > EPSILON)
                layer_height = height;
        if (! plate_tower) {
            // A copy's tower ends with its block (per-object prime towers): no final purge, which would also count in
            // its used filament.
            data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(WipeTower::ToolChangeResult{});
        } else if (data.tool_ordering.back().wipe_tower_partitions > 0) {
            // The wipe tower goes up to the last layer of the print.
            if (wipe_tower.layer_finished()) {
                // The wipe tower is printed to the top of the print and it has no space left for the final extruder purge.
                // Lift Z to the next layer.
                wipe_tower.set_layer(float(last_tower_z + layer_height), float(layer_height), 0, false, true);
            } else {
                // There is yet enough space at this layer of the wipe tower for the final purge.
            }
        } else {
            // The wipe tower does not reach the last print layer, perform the pruge at the last print layer.
            assert(data.tool_ordering.back().wipe_tower_partitions == 0);
            wipe_tower.set_layer(float(data.tool_ordering.back().print_z), float(layer_height), 0, false, true);
        }
        if (plate_tower)
            data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(wipe_tower.tool_change((unsigned int) (-1)));

        data.used_filament         = wipe_tower.get_used_filament();
        data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
        data.bed_outline           = wipe_tower.get_bed_outline();
        const Vec3d origin = this->get_plate_origin();
        walls.set_fake_extrusion_data(wipe_tower.position(), data.width, wipe_tower.get_height(),
                                      wipe_tower.get_layer_height(), data.depth, data.brim_width,
                                      {scale_(origin.x()), scale_(origin.y())});
        walls.rotation_angle = float(m_config.wipe_tower_rotation_angle.value);
        // The rib wall's real outline for the conflict checker, as Bambu Studio hands over its outer walls, or the
        // rectangle tower's wall.
        walls.outer_wall    = wipe_tower.get_outer_wall();
        walls.conflict_wall = wipe_tower.get_plain_wall();
    } else {
        // A copy's tower (per-object prime towers, PR 4) starts with the filament loaded when its block starts
        // (ByObjectBlock::loaded_extruder, as the Type 1 branch above): its block's ordering is not reordered for
        // priming, so all_extruders().back() need not be that filament.
        const unsigned int copy_start_extruder = plate_tower ? (unsigned int) -1 :
                                                 loaded_extruder != (unsigned int) -1 ? loaded_extruder :
                                                                                        data.tool_ordering.first_extruder();
        // Initialize the wipe tower.
        WipeTower2 wipe_tower(m_config, m_default_region_config, pos, m_origin, wipe_volumes,
                              plate_tower ? data.tool_ordering.first_extruder() : copy_start_extruder);
        if (!plate_tower)
            wipe_tower.set_object_tower(m_config);
        // Edge (consistent layer time PR 5): the single-filament time tower on WipeTower2. Every object layer has a tower
        // layer (ToolOrdering sets has_wipe_tower on every layer, as for smooth timelapse), none with a tool change.
        const bool time_tower = plate_tower && this->consistent_layer_time_tower();
        if (time_tower)
            wipe_tower.set_time_tower(m_config.consistent_layer_time_tower_loops.value, this->consistent_layer_time_conditioning());
        const std::vector<std::pair<coordf_t, std::vector<GCode::LayerToPrint>>> layers_to_print = tower_layers_to_print();
        size_t layers_to_print_idx = 0;
        // Edge (Type 2 material blocks, PR 2): a copy's tower bands itself from its own plan, as the plate tower does
        // (WipeTower2::material_blocks_wanted()); it has no final purge.

        // wipe_tower.set_retract();
        // wipe_tower.set_zhop();

        // Set the extruder & material properties at the wipe tower object.
        const PrintConfig &tower_temperature_config =
            this->config_with_object_temperatures(tower_temperature_storage, inst != nullptr ? inst->print_object : nullptr);
        for (size_t i = 0; i < number_of_extruders; ++i)
            wipe_tower.set_extruder(i, tower_temperature_config);

        if (plate_tower) {
            data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>(
                wipe_tower.prime((float)this->skirt_first_layer_height(), data.tool_ordering.all_extruders(), false));
        } else {
            // No print-start priming for a copy's tower (design 2.4): its block starts mid-print. The generator still
            // runs its priming pass, with the block's starting filament last, so the tower is laid out as a plate
            // tower whose priming is off (single_extruder_multi_material_priming, the U1's default) is today; the
            // priming lines themselves are dropped, and the export never asks for them (no plate tower).
            std::vector<unsigned int> tools = data.tool_ordering.all_extruders();
            tools.erase(std::remove(tools.begin(), tools.end(), copy_start_extruder), tools.end());
            tools.push_back(copy_start_extruder);
            wipe_tower.prime((float) this->skirt_first_layer_height(), tools, false);
            data.priming = Slic3r::make_unique<std::vector<WipeTower::ToolChangeResult>>();
        }

        // Lets go through the wipe tower layers and determine pairs of extruder changes for each
        // to pass to wipe_tower (so that it can use it for planning the layout of the tower)
        {
            unsigned int current_extruder_id = plate_tower ? data.tool_ordering.all_extruders().back() : copy_start_extruder;
            for (auto &layer_tools : data.tool_ordering.layer_tools()) { // for all layers
                if (!layer_tools.has_wipe_tower)
                    continue;
                while (layers_to_print_idx + 1 < layers_to_print.size() &&
                       layers_to_print[layers_to_print_idx].first + EPSILON < layer_tools.print_z) {
                    ++layers_to_print_idx;
                }

                const std::vector<GCode::LayerToPrint> *layers_with_same_print_z = nullptr;
                if (layers_to_print_idx < layers_to_print.size() &&
                    std::abs(layers_to_print[layers_to_print_idx].first - layer_tools.print_z) <= EPSILON) {
                    layers_with_same_print_z = &layers_to_print[layers_to_print_idx].second;
                }

                bool first_layer = &layer_tools == &data.tool_ordering.front();

                if (layers_with_same_print_z != nullptr) {
                    const std::vector<LocalZWipeTowerToolchange> local_z_toolchanges =
                        collect_local_z_wipe_tower_toolchanges(*this, *layers_with_same_print_z, int(current_extruder_id));
                    if (!local_z_toolchanges.empty()) {
                        std::ostringstream local_z_sequence;
                        for (size_t toolchange_idx = 0; toolchange_idx < local_z_toolchanges.size(); ++toolchange_idx) {
                            if (toolchange_idx != 0)
                                local_z_sequence << ",";
                            local_z_sequence << local_z_toolchanges[toolchange_idx].old_tool << "->"
                                             << local_z_toolchanges[toolchange_idx].new_tool;
                        }

                        BOOST_LOG_TRIVIAL(debug) << "Local-Z wipe tower preplan"
                                                 << " print_z=" << layer_tools.print_z
                                                 << " start_tool=" << current_extruder_id
                                                 << " nominal_toolchanges=" << layer_tools.extruders.size()
                                                 << " local_z_toolchanges=" << local_z_toolchanges.size()
                                                 << " sequence=" << local_z_sequence.str();
                    }
                    // D10 (mixed color sublayer): a Ratio pass on a shared nozzle gets the full flush, as a filament change
                    // does; across heads it only primes. Subdivide passes keep the prime volume.
                    const bool ratio_layer = !local_z_toolchanges.empty() && local_z_layers_have_ratio_pass(*layers_with_same_print_z);
                    const bool shared_nozzle = m_config.purge_in_prime_tower && m_config.single_extruder_multi_material;
                    for (const LocalZWipeTowerToolchange &toolchange : local_z_toolchanges) {
                        float volume = (float) m_config.prime_volume;
                        if (ratio_layer && toolchange.old_tool < wipe_volumes.size() && toolchange.new_tool < wipe_volumes[toolchange.old_tool].size())
                            volume = mixed_ratio_toolchange_purge_volume(shared_nozzle, wipe_volumes[toolchange.old_tool][toolchange.new_tool],
                                                                         float(m_config.flush_multiplier), volume);
                        wipe_tower.plan_local_z_toolchange((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height,
                                                           toolchange.old_tool, toolchange.new_tool, volume);
                    }
                    if (!local_z_toolchanges.empty())
                        current_extruder_id = local_z_toolchanges.back().new_tool;
                }

                const std::vector<unsigned int> nominal_layer_extruders =
                    layer_tools.nominal_extruder_order(int(current_extruder_id));

                wipe_tower.plan_toolchange((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height, current_extruder_id,
                                           current_extruder_id, false);
                for (const auto extruder_id : nominal_layer_extruders) {
                    if ((first_layer && extruder_id == data.tool_ordering.all_extruders().back()) || extruder_id !=
                        current_extruder_id) {
                        float volume_to_wipe = m_config.prime_volume;
                        if (m_config.purge_in_prime_tower && m_config.single_extruder_multi_material) {
                            volume_to_wipe = wipe_volumes[current_extruder_id][extruder_id]; // total volume to wipe after this toolchange
                            volume_to_wipe *= m_config.flush_multiplier;
                            // Not all of that can be used for infill purging:
                            volume_to_wipe -= (float) get_value_at(m_config, m_config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, extruder_id);

                            // try to assign some infills/objects for the wiping:
                            // Not for a copy's tower (design D9): the marking walks every object of the plate, and the
                            // other copies print in other blocks. Its whole flush goes to the tower.
                            if (plate_tower) {
                                const float flush = volume_to_wipe;
                                volume_to_wipe = layer_tools.wiping_extrusions().mark_wiping_extrusions(*this, current_extruder_id, extruder_id,
                                                                                                        volume_to_wipe);
                                data.flush_into_print |= volume_to_wipe < flush;
                            }

                            // add back the minimal amount toforce on the wipe tower:
                            volume_to_wipe += (float) get_value_at(m_config, m_config.filament_minimal_purge_on_wipe_tower, ConfigFlowDomain::Filament, extruder_id);
                        }

                        // request a toolchange at the wipe tower with at least volume_to_wipe purging amount
                        wipe_tower.plan_toolchange((float) layer_tools.wipe_tower_print_z, (float) layer_tools.wipe_tower_layer_height,
                                                   current_extruder_id, extruder_id, volume_to_wipe);
                        current_extruder_id = extruder_id;
                    }
                }

                layer_tools.wiping_extrusions().ensure_perimeters_infills_order(*this);
                // Edge (consistent layer time PR 5): the time tower plans every layer, as the Type 1 branch does for it
                // and for smooth timelapse; with one filament no layer has a tool change (partitions 0).
                if (&layer_tools == &data.tool_ordering.back() || (!time_tower && (&layer_tools + 1)->wipe_tower_partitions == 0))
                    break;
            }
        }

        // Generate the wipe tower layers.
        data.tool_changes.reserve(data.tool_ordering.layer_tools().size());
        data.local_z_tool_changes.reserve(data.tool_ordering.layer_tools().size());
        wipe_tower.generate(data.tool_changes, data.local_z_tool_changes);
        BOOST_LOG_TRIVIAL(debug) << "Wipe tower generation completed"
                                 << " nominal_layers=" << data.tool_changes.size()
                                 << " local_z_layers=" << data.local_z_tool_changes.size();
        // Orca #15035: a rib tower is placed by the box around its first-layer wall (the generator
        // shifts its output by the rib offset so that box starts at the tower position), which is
        // also the square the pre-slice estimate reserves for it: report that box, not the body.
        // Any other wall reports the body, as before.
        const Vec2f wt_footprint            = wipe_tower.get_footprint_size();
        data.depth             = wt_footprint.y();
        data.width             = wt_footprint.x();
        data.z_and_depth_pairs = wipe_tower.get_z_and_depth_pairs();
        data.local_z_reserve_boxes = wipe_tower.get_local_z_reserve_boxes();
        data.brim_width        = wipe_tower.get_brim_width();
        data.height            = wipe_tower.get_wipe_tower_height();
        data.bed_outline       = wipe_tower.get_bed_outline();
        // Only a cone wall prints the stabilization cone, whatever cone angle the config holds.
        const float cone_angle = m_config.wipe_tower_wall_type.value == WipeTowerWallType::wtwCone ?
                                     float(m_config.wipe_tower_cone_angle) : 0.f;
        data.construct_mesh(wipe_tower.width(), wipe_tower.get_depth(), wipe_tower.get_wipe_tower_height(),
                                         wipe_tower.get_brim_width(), m_config.wipe_tower_wall_type.value == WipeTowerWallType::wtwRib,
                                         float(m_config.wipe_tower_rib_width), float(m_config.wipe_tower_extra_rib_length),
                                         m_config.wipe_tower_fillet_wall, cone_angle);
        if (wipe_tower.is_rib_wall() && ! wipe_tower.get_first_layer_wall().empty()) {
            // Orca #15035: the printed first layer, the rib wall and the brim loops laid around it (as the
            // Type1 rib tower above), so the off-bed check, the timelapse keep-out and the skirt see the
            // ribs instead of the body box.
            Polygon bottom = wipe_tower.get_first_layer_wall();
            if (wipe_tower.get_brim_width() > EPSILON) {
                Polygons brimmed = offset(bottom, float(scale_(wipe_tower.get_brim_width())));
                if (! brimmed.empty())
                    bottom = brimmed.front();
            }
            data.wipe_tower_mesh_data->bottom = std::move(bottom);
        }

        // Unload the current filament over the purge tower when the printer is SEMM, or when the
        // current tool rams on a multi-tool. A toolchanger with ramming off (U1) has nothing to
        // park on the tower, matching base — skip the final purge entirely.
        //
        // enable_filament_ramming is a printer-head property. Toolchangers (U1) ship it off even
        // when a filament profile has filament_multitool_ramming on; without the printer flag
        // there is nothing to park, so do not treat the filament bit as a reason to purge.
        const unsigned int current_tool = static_cast<unsigned int>(wipe_tower.current_tool());
        // Local-Z / realigned tool ordering can disagree with WipeTower2's current tool
        // in Debug; do not assert. The tower's own current tool is what ramming uses.
        if (current_tool != data.tool_ordering.last_extruder())
            BOOST_LOG_TRIVIAL(warning) << "WipeTower2 current_tool=" << current_tool
                                       << " != tool_ordering.last_extruder="
                                       << data.tool_ordering.last_extruder();
        const bool printer_rams     = m_config.enable_filament_ramming;
        const bool filament_rams    = m_config.filament_multitool_ramming.get_at(current_tool);
        const bool need_final_purge = m_config.single_extruder_multi_material || (printer_rams && filament_rams);
        // Matches WipeTower2::toolchange_Unload's do_ramming: SEMM rams only with the printer
        // flag, multi-tool rams from the filament bit. SEMM with ramming off deposits nothing,
        // so there is no reason to drop onto the tower.
        const bool will_ram         = (m_config.single_extruder_multi_material && printer_rams) || filament_rams;
        data.final_purge_drop     = false;
        data.final_purge_will_ram = will_ram;
        if (! plate_tower || time_tower) {
            // A copy's tower ends with its block (per-object prime towers, design 2.4): no final purge, which would
            // also unload the filament at the end of every block and count in the tower's used filament.
            // Edge (consistent layer time PR 5): nor on the single-filament time tower: one filament, never changed, so
            // the print ends as it does without the mode (no unload or ram at the end on a SEMM printer).
            data.final_purge_will_ram  = false;
            data.final_purge           = Slic3r::make_unique<WipeTower::ToolChangeResult>(WipeTower::ToolChangeResult{});
            data.used_filament         = wipe_tower.get_used_filament();
            data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
        } else if (need_final_purge) {
            // Target the tower's own last active layer, not the object's top print_z, so the
            // extra layer sits on the real tower instead of mid-air. finish_layer() runs every
            // layer, so layer_finished() is true at the end and the extra set_layer is always
            // taken. BBL's Type1 block above is left on the old object-top path: Edge's
            // finalize() skips BBL, so that block never reaches G-code.
            //
            // Generate BOTH variants now. Clearance (and z_offset / toolhead radius) can
            // change without remaking the tower (instance drag, wipe_tower_x/y, steps_gcode
            // clearance keys). select_final_purge_variant() picks later with a fresh check.
            // The extra set_layer does NOT always trip the height guard: a one-layer tower
            // resets m_num_layer_changes (is_first_layer stays true), so the no-drop copy
            // uses set_suppress_ramming instead.
            coordf_t     layer_height = last_active_wipe_tower_layer_height(data.tool_ordering);
            // Mixed layer heights: the fallback is the finest object's height, which the tower follows, not the first object's.
            const bool mixed_layering = data.tool_ordering.mixed_layering();
            if (layer_height <= EPSILON)
                layer_height = mixed_layering ? this->wipe_tower_mixed_layering_height() : tower_object->config().layer_height.value;
            // The Z of the tower layer the last active layer prints on, on every plate (review (h)): a Precise Z sliver
            // that joined the tower layer below is above it by less than the minimum layer height, and the purge layer
            // goes on the real tower top. The same Z as before wherever the last active layer starts its own tower layer.
            const coordf_t last_z = last_active_wipe_tower_layer_z(data.tool_ordering);
            data.final_purge_last_z        = last_z;
            data.final_purge_layer_height  = layer_height;
            if (wipe_tower.layer_finished())
                wipe_tower.set_layer(float(last_z + layer_height), float(layer_height), 0, false, true);
            WipeTower2 drop_tower = wipe_tower;
            WipeTower2 stay_tower = wipe_tower;
            drop_tower.set_final_purge_on_tower(true);
            stay_tower.set_suppress_ramming(true);
            data.final_purge_on_tower = Slic3r::make_unique<WipeTower::ToolChangeResult>(
                drop_tower.tool_change((unsigned int) (-1)));
            data.final_purge_no_drop = Slic3r::make_unique<WipeTower::ToolChangeResult>(
                stay_tower.tool_change((unsigned int) (-1)));
            // Filament stats from one variant only (the no-drop unload, matching base).
            data.used_filament         = stay_tower.get_used_filament();
            data.number_of_toolchanges = stay_tower.get_number_of_toolchanges();
            data.final_purge           = Slic3r::make_unique<WipeTower::ToolChangeResult>(
                *data.final_purge_no_drop);
            this->select_final_purge_variant(data);
        } else {
            data.final_purge = Slic3r::make_unique<WipeTower::ToolChangeResult>(WipeTower::ToolChangeResult{});
            data.used_filament         = wipe_tower.get_used_filament();
            data.number_of_toolchanges = wipe_tower.get_number_of_toolchanges();
        }
        const Vec3d origin = this->get_plate_origin();
        walls.set_fake_extrusion_data(wipe_tower.position(), wipe_tower.width(), wipe_tower.get_wipe_tower_height(),
                                      config().initial_layer_print_height, data.depth,
                                      data.z_and_depth_pairs, data.brim_width,
                                      config().wipe_tower_rotation_angle, cone_angle,
                                      {scale_(origin.x()), scale_(origin.y())});
        walls.outer_wall    = wipe_tower.get_outer_wall();
        walls.conflict_wall = wipe_tower.get_printed_wall();
    }

    // The clamps and checks above work from estimates; re-test the exact generated footprint
    // so an off-plate tower fails with a clear error instead of exporting unprintable G-code.
    if (data.wipe_tower_mesh_data) {
        Polygon footprint = data.wipe_tower_mesh_data->bottom; // includes brim
        footprint.rotate(Geometry::deg2rad(m_config.wipe_tower_rotation_angle.value));
        footprint.translate(Point(scale_(pos.x()), scale_(pos.y())));
        Polygon printable_poly;
        printable_poly.points = get_bed_shape(m_config);
        const Polygons printable_polys{printable_poly};
        if (!printable_poly.empty() && !diff(Polygons{footprint}, printable_polys).empty()) {
            const BoundingBox fp = get_extents(footprint);
            const BoundingBox pr = get_extents(printable_polys);
            BOOST_LOG_TRIVIAL(error) << boost::format("wipe tower footprint [%1%,%2%]-[%3%,%4%] leaves printable [%5%,%6%]-[%7%,%8%]") %
                unscaled(fp.min.x()) % unscaled(fp.min.y()) % unscaled(fp.max.x()) % unscaled(fp.max.y()) %
                unscaled(pr.min.x()) % unscaled(pr.min.y()) % unscaled(pr.max.x()) % unscaled(pr.max.y());
            throw Slic3r::SlicingError(L("Prime Tower") + L(" is partially outside the printable area, and it cannot be printed.\n") +
                                       mixed_layering_tower_depth_hint(*this));
        }
        // Keep the existing msgid (do not add "an").
        if (!intersection(get_bed_excluded_area(m_config), Polygons{footprint}).empty())
            throw Slic3r::SlicingError(L("Prime Tower") + L(" is too close to exclusion area, and collisions will be caused.\n"));
    }
}

void WipeTowerData::construct_mesh(float width, float depth, float height, float brim_width, bool /*is_rib_wipe_tower*/, float /*rib_width*/, float /*rib_length*/, bool /*fillet_wall*/, float cone_angle)
{
    wipe_tower_mesh_data = WipeTowerMeshData{};
    if (width <= EPSILON || depth <= EPSILON)
        return;
    wipe_tower_mesh_data->bottom = WipeTower2::cone_base_polygon(width, depth, height, cone_angle);
    if (brim_width > EPSILON) {
        Polygons brimmed = offset(wipe_tower_mesh_data->bottom, float(scale_(brim_width)));
        if (!brimmed.empty())
            wipe_tower_mesh_data->bottom = brimmed.front();
    }
}

// Generate a recommended G-code output file name based on the format template, default extension, and template parameters
// (timestamps, object placeholders derived from the model, current placeholder prameters and print statistics.
// Use the final print statistics if available, or just keep the print statistics placeholders if not available yet (before G-code is finalized).
std::string Print::output_filename(const std::string &filename_base) const
{
    // Set the placeholders for the data know first after the G-code export is finished.
    // These values will be just propagated into the output file name.
    DynamicConfig config = this->finished() ? this->print_statistics().config() : this->print_statistics().placeholders();
    config.set_key_value("num_filaments", new ConfigOptionInt((int)m_config.nozzle_diameter.size()));
    config.set_key_value("num_extruders", new ConfigOptionInt((int) m_config.nozzle_diameter.size()));
    config.set_key_value("plate_name", new ConfigOptionString(get_plate_name()));
    config.set_key_value("plate_number", new ConfigOptionString(get_plate_number_formatted()));
    config.set_key_value("model_name", new ConfigOptionString(get_model_name()));

    // the same type of filament contains multiple names, support exporting according to the filament name
    auto full_print_config = this->full_print_config();
    const ConfigOptionStrings* filament_settings_id = full_print_config.option<ConfigOptionStrings>("filament_settings_id");
    std::string filament_name = "";
    auto extruders = this->extruders(true);
    if(!extruders.empty()) {
        // first extruder is the default extruder
        int extruder_id = extruders.front();
        if(filament_settings_id->values.size() > extruder_id) {
            filament_name = filament_settings_id->values[extruder_id];
        }
    }
    size_t end_pos = filament_name.find_first_of("@");
    if (end_pos != std::string::npos) {
        filament_name = filament_name.substr(0, end_pos);
    }
    config.set_key_value("filament_name", new ConfigOptionString(filament_name));

    return this->PrintBase::output_filename(m_config.filename_format.value, ".gcode", filename_base, &config);
}

std::string Print::get_model_name() const
{
    if (model().model_info != nullptr)
    {
        return model().model_info->model_name;
    } else {
        return "";
    }
}

std::string Print::get_plate_number_formatted() const
{
    std::string plate_number = std::to_string(get_plate_index() + 1);
    static const size_t n_zero = 2;

    return std::string(n_zero - std::min(n_zero, plate_number.length()), '0') + plate_number;
}

//BBS: add gcode file preload logic
void Print::set_gcode_file_ready()
{
    this->set_started(psGCodeExport);
	this->set_done(psGCodeExport);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(": done");
}
//BBS: add gcode file preload logic
void Print::set_gcode_file_invalidated()
{
    this->invalidate_step(psGCodeExport);
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(": done");
}

bool Print::exports_zeroed_flush_volumes() const
{
    return m_wipe_tower_data.flush_into_tower && flush_into_prime_tower_experimental(m_config.printer_model.value);
}

void Print::warn_if_tower_flush_large()
{
    // D8 (tests/design_tower_only_flush.md): a tower that also holds the flush grows with the flush volumes, the multiplier
    // and the colours per layer. Warn once it covers more than tower_flush_large_share() of the bed.
    const WipeTowerData &data = m_wipe_tower_data;
    if (!data.flush_into_tower || data.width <= 0.f || data.depth <= 0.f)
        return;
    const double tower_w   = double(data.width) + 2. * double(data.brim_width);
    const double tower_d   = double(data.depth) + 2. * double(data.brim_width);
    const auto  &bed       = m_config.printable_area.values;
    double       bed_area  = 0.;
    for (size_t i = 0; i < bed.size(); ++i) {
        const Vec2d &a = bed[i];
        const Vec2d &b = bed[(i + 1) % bed.size()];
        bed_area += a.x() * b.y() - b.x() * a.y();
    }
    bed_area = std::abs(bed_area) * 0.5;
    if (!tower_flush_tower_too_large(tower_w * tower_d, bed_area))
        return;
    const std::string text = (boost::format(L("The prime tower covers %1%%% of the bed (%2% x %3% mm) because \"Flush into prime "
                                              "tower\" puts every filament change's flush on it. Lower the flush multiplier or the "
                                              "flushing volumes, use fewer colours per layer, or turn the option off.")) %
                              int(std::round(100. * tower_w * tower_d / bed_area)) % int(std::round(tower_w)) % int(std::round(tower_d)))
                                 .str();
    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, text, PrintStateBase::SlicingTowerFlushLarge);
}

size_t Print::mixed_layering_extra_tool_changes() const
{
    // The tool changes made on layers that join the tower layer below: with one layer height they would have fallen on a
    // tower layer of their own, shared with the other objects' changes (design 3.2: 66 of 229 on the X1C 0.12 + 0.20
    // plate, whose all-0.12 version makes 163).
    const ToolOrdering &ordering = m_wipe_tower_data.tool_ordering;
    if (! ordering.mixed_layering())
        return 0;
    size_t       changes = 0;
    unsigned int current = (unsigned int) -1;
    for (const LayerTools &lt : ordering)
        for (const unsigned int extruder : lt.extruders) {
            if (current != (unsigned int) -1 && extruder != current && lt.joins_wipe_tower_layer_below())
                ++changes;
            current = extruder;
        }
    return changes;
}

std::string Print::mixed_layering_height_hint() const
{
    // Objects with a variable layer height profile or height range modifiers have no one height to change: no hint.
    std::vector<double> heights;
    for (const PrintObject *object : m_objects) {
        if (object->model_object()->has_custom_layering())
            return {};
        heights.push_back(object->slicing_parameters().layer_height);
    }
    const auto [min_height, max_height]                  = nozzle_layer_height_limits(m_config);
    const std::vector<std::pair<double, double>> changes = mixed_layering_whole_multiples(heights, min_height, max_height);
    if (changes.empty())
        return {};
    // 0.2 reads 0.20, 0.125 keeps its third decimal.
    auto mm = [](double height) {
        std::string s = float_to_string_decimal_point(height, 3);
        while (s.size() > 4 && s.back() == '0' && s[s.size() - 3] != '.')
            s.pop_back();
        return s;
    };
    double finest = heights.front();
    for (double height : heights)
        if (height > EPSILON)
            finest = std::min(finest, height);
    std::string list;
    for (const auto &[height, suggestion] : changes) {
        if (! list.empty())
            list += ", ";
        // TRN A suggested object layer height: %1% the suggested one, %2% the one the objects use now (both in mm).
        list += (boost::format(L("%1% mm instead of %2% mm")) % mm(suggestion) % mm(height)).str();
    }
    // TRN %1%: the finest object layer height in mm. %2%: a list of "0.24 mm instead of 0.20 mm".
    return (boost::format(L("Layer heights that are whole multiples of %1% mm would share every tool change: %2%.")) % mm(finest) % list).str();
}

// Mixed layer heights (PR 3 review (c)): the plater placed the tower by the pre-slice estimate, and on a plate with a
// variable layer height profile the conflict checker is off, so nothing else compares the tower made with the objects.
// The generated tower (brim included, at its position) against every object instance's outline: a NON_CRITICAL warning
// (SlicingMixedLayeringTowerPlacement) when it overlaps one, or else when it came out larger than the box shown before
// slicing. Warnings only: the G-code is the same. Run in psSkirtBrim, which moving the tower or an object re-runs.
void Print::warn_mixed_layering_tower_placement(const WipeTowerFootprint &estimate)
{
    const WipeTowerData &data = m_wipe_tower_data;
    if (data.width <= 0.f || data.depth <= 0.f)
        return;
    WipeTowerFootprint made;
    made.width       = double(data.width);
    made.depth       = double(data.depth);
    made.height      = double(data.height);
    made.brim_width  = double(data.brim_width);
    const Vec3d origin = this->get_plate_origin();
    const Polygon tower = placed_wipe_tower_footprint(m_config, made, Vec2d(m_config.wipe_tower_x.get_at(m_plate_index) + origin.x(),
                                                                            m_config.wipe_tower_y.get_at(m_plate_index) + origin.y()));
    if (tower.empty())
        return;
    std::string overlapping;
    for (const PrintObject *object : m_objects) {
        for (const PrintInstance &instance : object->instances()) {
            const Polygon hull = object->model_object()->convex_hull_2d(instance.model_instance->get_matrix());
            if (!hull.empty() && !intersection(Polygons{ tower }, Polygons{ hull }).empty()) {
                overlapping = object->model_object()->name;
                break;
            }
        }
        if (!overlapping.empty())
            break;
    }
    // Larger than the box by more than this in width or depth (the estimate rounds to whole loops).
    const double tolerance = 0.5;
    const bool   larger    = made.width > estimate.width + tolerance || made.depth > estimate.depth + tolerance;
    std::string  text;
    if (!overlapping.empty())
        // TRN %1%: an object's name.
        text = (boost::format(L("The prime tower as sliced overlaps \"%1%\". Move the prime tower or the object "
                                "before printing.")) %
                overlapping)
                   .str();
    else if (larger)
        // TRN %1% x %2%: the tower's size; %3% x %4%: the size shown before slicing (mm).
        text = (boost::format(L("The prime tower came out larger than shown before slicing (%1% x %2% mm instead of %3% x %4% mm). "
                                "Check that it stays clear of the objects.")) %
                int(std::ceil(made.width)) % int(std::ceil(made.depth)) % int(std::ceil(estimate.width)) % int(std::ceil(estimate.depth)))
                   .str();
    if (!text.empty())
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, text, PrintStateBase::SlicingMixedLayeringTowerPlacement);
}

void Print::warn_mixed_layering()
{
    const WipeTowerData &data = m_wipe_tower_data;
    if (! data.tool_ordering.mixed_layering())
        return;
    // The pre-slice box against the tower made (the estimate's accuracy, for gate logs); S3: with and without the shared
    // tool pass.
    const WipeTowerFootprint estimate  = this->estimate_plate_wipe_tower_footprint();
    const WipeTowerFootprint unshared  = this->estimate_plate_wipe_tower_footprint(false);
    BOOST_LOG_TRIVIAL(warning) << boost::format("Mixed layer heights: prime tower estimated %1% x %2% mm (brim %3%; %9% x %10% without "
                                                "the shared tool pass), generated %4% x %5% mm (brim %6%), at %7%, %8%") %
                                      estimate.width % estimate.depth % estimate.brim_width % data.width % data.depth % data.brim_width %
                                      m_config.wipe_tower_x.get_at(m_plate_index) % m_config.wipe_tower_y.get_at(m_plate_index) %
                                      unshared.width % unshared.depth;
    const MixedLayeringSharedPlan &plan = data.tool_ordering.shared_pass();
    log_shared_pass(plan);
    const size_t extra = this->mixed_layering_extra_tool_changes();
    std::string  text;
    if (plan.applied) {
        // S3: the plate shares its tool changes; any left over still join the tower layer below.
        text = shared_pass_note(plan);
        if (extra > 0) {
            // S3 review (f2): the changes the groups could not take, one or more.
            if (extra == 1)
                text += " " + std::string(L("1 tool change could not be shared."));
            else
                // TRN %1%: a number of tool changes, more than one.
                text += " " + (boost::format(L("%1% tool changes could not be shared.")) % extra).str();
            if (plan.close_pairs > 0 || plan.near_tower > 0)
                text += " " + std::string(L("Some objects stand too close to each other or to the prime tower to share them."));
        }
    } else if (extra > 0) {
        size_t       all     = 0;
        unsigned int current = (unsigned int) -1;
        for (const LayerTools &lt : data.tool_ordering)
            for (const unsigned int extruder : lt.extruders) {
                if (current != (unsigned int) -1 && extruder != current)
                    ++all;
                current = extruder;
            }
        // TRN %1% and %2%: numbers of tool changes.
        text = (boost::format(L("The objects have different layer heights, so they cannot share their tool changes. "
                                "This plate needs %1% extra tool changes (%2% in all), which add purging and make the "
                                "prime tower larger.")) %
                extra % all)
                   .str();
        // S3: the shared tool pass is on but the objects stand too close to share.
        if (plan.requested && plan.members.empty() && (plan.close_pairs > 0 || plan.near_tower > 0)) {
            const std::vector<double> &nozzles = m_config.nozzle_diameter.values;
            const double clearance = mixed_layering_shared_clearance(nozzles.empty() ? 0. : *std::max_element(nozzles.begin(), nozzles.end()));
            // TRN %1%: a distance in mm.
            text += " " + (boost::format(L("Objects at least %1% mm apart from each other and from the prime tower would share them.")) %
                           float_to_string_decimal_point(clearance))
                              .str();
        }
    }
    // Ladder L2 (D10): the whole-multiple heights that would share every change. Only while changes are left over.
    if (extra > 0)
        if (const std::string hint = this->mixed_layering_height_hint(); ! hint.empty())
            text += " " + hint;
    if (! text.empty())
        this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, text, PrintStateBase::SlicingMixedLayeringToolChanges);
    if (data.width <= 0.f || data.depth <= 0.f)
        return;
    // The tower-only flush warning's measure (warn_if_tower_flush_large()), which already speaks for a tower holding the
    // flush.
    const double tower_w  = double(data.width) + 2. * double(data.brim_width);
    const double tower_d  = double(data.depth) + 2. * double(data.brim_width);
    const auto  &bed      = m_config.printable_area.values;
    double       bed_area = 0.;
    for (size_t i = 0; i < bed.size(); ++i) {
        const Vec2d &a = bed[i];
        const Vec2d &b = bed[(i + 1) % bed.size()];
        bed_area += a.x() * b.y() - b.x() * a.y();
    }
    bed_area = std::abs(bed_area) * 0.5;
    if (data.flush_into_tower || ! tower_flush_tower_too_large(tower_w * tower_d, bed_area))
        return;
    // S3 review (f1): a grouped plate shares what it can; the tower is large for the changes left.
    const std::string large = plan.applied ?
        (boost::format(L("The prime tower covers %1%%% of the bed (%2% x %3% mm). The objects have different layer heights "
                         "and share the tool changes they can. Give the objects the same layer height, or use fewer colours "
                         "per layer.")) %
         int(std::round(100. * tower_w * tower_d / bed_area)) % int(std::round(tower_w)) % int(std::round(tower_d)))
            .str() :
        (boost::format(L("The prime tower covers %1%%% of the bed (%2% x %3% mm) because the objects have different "
                         "layer heights and do not share their tool changes. Give the objects the same layer "
                         "height, or use fewer colours per layer.")) %
         int(std::round(100. * tower_w * tower_d / bed_area)) % int(std::round(tower_w)) % int(std::round(tower_d)))
            .str();
    this->active_step_add_warning(PrintStateBase::WarningLevel::NON_CRITICAL, large, PrintStateBase::SlicingMixedLayeringTowerLarge);
}

bool Print::set_gcode_filament_prices(bool include)
{
    std::scoped_lock<std::mutex> lock(this->state_mutex());
    if (m_gcode_filament_prices == include)
        return false;
    m_gcode_filament_prices = include;
    // Only the export writes the prices: slicing results stay valid.
    return this->invalidate_step(psGCodeExport);
}

bool Print::set_post_process_after_slicing(bool on)
{
    std::scoped_lock<std::mutex> lock(this->state_mutex());
    if (m_post_process_after_slicing == on)
        return false;
    m_post_process_after_slicing = on;
    // Bambu printers post-process after slicing either way, and with nothing to run the G-code is the same.
    if (m_isBBLPrinter || !has_post_processing(m_full_print_config))
        return false;
    // Only where the scripts run changes: slicing results stay valid, the export runs again.
    return this->invalidate_step(psGCodeExport);
}

bool Print::post_processes_after_slicing() const
{
    return post_process_after_slicing(m_isBBLPrinter, m_post_process_after_slicing);
}

void Print::record_gcode_post_processed(const std::string &seen_output_name, const std::string &requested_output_name)
{
    const PrintStateBase::StateWithTimeStamp state = this->step_state_with_timestamp(psGCodeExport);
    std::lock_guard<std::mutex> lock(m_gcode_post_process_mutex);
    if (state.state != PrintStateBase::DONE) {
        m_gcode_post_process_record = GCodePostProcessRecord();
        return;
    }
    m_gcode_post_process_record.export_timestamp      = state.timestamp;
    m_gcode_post_process_record.seen_output_name      = seen_output_name;
    m_gcode_post_process_record.requested_output_name = requested_output_name;
}

bool Print::gcode_post_processed(std::string *seen_output_name, std::string *requested_output_name) const
{
    const PrintStateBase::StateWithTimeStamp state = this->step_state_with_timestamp(psGCodeExport);
    std::lock_guard<std::mutex> lock(m_gcode_post_process_mutex);
    // Every change of psGCodeExport's state takes a new timestamp, so a re-export (or an invalidation, or G-code
    // loaded from a 3MF) never matches the export that was post-processed.
    if (state.state != PrintStateBase::DONE || m_gcode_post_process_record.export_timestamp == 0 ||
        state.timestamp != m_gcode_post_process_record.export_timestamp)
        return false;
    if (seen_output_name != nullptr)
        *seen_output_name = m_gcode_post_process_record.seen_output_name;
    if (requested_output_name != nullptr)
        *requested_output_name = m_gcode_post_process_record.requested_output_name;
    return true;
}

bool Print::post_process_gcode_after_slicing(const std::string &gcode_path, const std::string &seen_output_name,
                                             GCodeProcessorResult *result, const DynamicPrintConfig *config)
{
    const DynamicPrintConfig &pp_config = config != nullptr ? *config : m_full_print_config;
    if (!has_post_processing(pp_config))
        return false;
    std::string requested_output_name;
    try {
        if (!run_post_process_after_slicing(gcode_path, seen_output_name, pp_config, [this] { return this->canceled(); },
                                            requested_output_name))
            return false;
    } catch (...) {
        // A failed script or plugin may have left the G-code half edited, so the next run exports
        // it again instead of reusing it.
        this->invalidate_step_from_worker(psGCodeExport);
        throw;
    }
    if (result != nullptr)
        this->reload_gcode_moves(result);
    this->record_gcode_post_processed(seen_output_name, requested_output_name);
    return true;
}

//BBS: add gcode file preload logic
void Print::export_gcode_from_previous_file(const std::string& file, GCodeProcessorResult* result, ThumbnailsGeneratorCallback thumbnail_cb)
{
    EDGE_LIFECYCLE_FIRE(LifecycleEvent::GCodeExportStarted,
        ctx.id                 = std::to_string(m_model.id().id);
        ctx.name               = get_model_name();
        ctx.code               = LifecycleEvtCode::Ok;
        ctx.msg                = file;
        ctx.cancellation_check = [this]() { return canceled(); };);

    try {
        GCodeProcessor processor;
        GCodeProcessor::s_IsBBLPrinter = is_BBL_printer();
        const Vec3d origin = this->get_plate_origin();
        processor.set_xy_offset(origin(0), origin(1));
        //processor.enable_producers(true);
        processor.process_file(file);

        *result = std::move(processor.extract_result());

        // A G-code exported with the filament prices left out (or an older one without time_cost)
        // still gets its cost: this Print holds the project's config the G-code was sliced with,
        // so take the prices from there instead of showing 0.00 until the next reslice.
        if (!result->has_filament_costs) {
            const size_t n = std::max(result->extruders_count, m_config.filament_cost.values.size());
            result->filament_costs.resize(n, 0.f);
            for (size_t i = 0; i < n; ++i)
                result->filament_costs[i] = static_cast<float>(m_config.filament_cost.get_at(i));
            result->has_filament_costs = !m_config.filament_cost.values.empty();
        }
        if (!result->has_time_cost) {
            result->time_cost    = m_config.time_cost.value;
            result->has_time_cost = true;
        }
        m_print_statistics.total_cost = compute_cost(*result).total;
    } catch (std::exception & EDGE_LIFECYCLE_ONLY(ex)) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ <<  boost::format(": found errors when process gcode file %1%") %file.c_str();
        EDGE_LIFECYCLE_FIRE(LifecycleEvent::GCodeExportFinished,
            ctx.id                 = std::to_string(m_model.id().id);
            ctx.name               = get_model_name();
            ctx.code               = LifecycleEvtCode::Error;
            ctx.msg                = file + "\n" + ex.what();
            ctx.cancellation_check = [this]() { return canceled(); };);
        throw Slic3r::RuntimeError(
            std::string("Failed to process the G-code file ") + file + " from previous 3mf\n");
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ <<  boost::format(":  process the G-code file %1% successfully")%file.c_str();

    EDGE_LIFECYCLE_FIRE(LifecycleEvent::GCodeExportFinished,
        ctx.id                 = std::to_string(m_model.id().id);
        ctx.name               = get_model_name();
        ctx.code               = LifecycleEvtCode::Ok;
        ctx.msg                = file;
        ctx.cancellation_check = [this]() { return canceled(); };);
}

bool Print::reload_gcode_moves(GCodeProcessorResult* result) const
{
    GCodeProcessor processor;
    GCodeProcessor::s_IsBBLPrinter = is_BBL_printer();
    const Vec3d origin = this->get_plate_origin();
    processor.set_xy_offset(origin(0), origin(1));
    // Orca keeps nozzle_group_result on GCodeProcessorResult and re-seeds the
    // processor from it; Edge stores grouping on Print instead, so the rest of
    // `result` (including anything the preview does not re-read) is simply kept.
    try {
        processor.process_file(result->filename);
    } catch (const std::exception& ex) {
        // The edited file is what gets printed, so failing to preview it must not fail the slice.
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": cannot re-read the G-code file " << result->filename << ": " << ex.what();
        std::lock_guard<std::mutex> lock(result->result_mutex);
        result->lines_ends.clear();
        return false;
    }

    GCodeProcessorResult& reloaded = processor.result();
    std::lock_guard<std::mutex> lock(result->result_mutex);
    result->moves          = std::move(reloaded.moves);
    result->lines_ends     = std::move(reloaded.lines_ends);
    result->moves_released = false;
    return true;
}

bool Print::release_slice_data()
{
    if (!this->is_step_done(psGCodeExport))
        return false;
    bool has_layers = false;
    for (const PrintObject *object : m_objects)
        has_layers |= object->layer_count() > 0 || !object->support_layers().empty();
    if (!has_layers)
        return false;

    // The first layers first: a sharing object's layers are its source's, and clear_shared_object() drops them.
    for (PrintObject *object : m_objects)
        object->remember_first_layer_for_release();
    {
        std::scoped_lock<std::mutex> lock(this->state_mutex());
        for (PrintObject *object : m_objects)
            object->clear_shared_object();
        for (PrintObject *object : m_objects)
            object->release_slice_data();
        // Every step but the export, so nothing that needs the layers reads as done. An edit that invalidates the
        // export then runs the whole slice again (the objects' steps are all undone).
        this->invalidate_steps_without_cancel({ psWipeTower, psSkirtBrim, psConflictCheck });
        m_slice_data_released = true;
    }
    BOOST_LOG_TRIVIAL(info) << "Low RAM mode: plate " << (m_plate_index + 1) << " released its layers after the G-code export";
    return true;
}

std::tuple<float, float> Print::object_skirt_offset(double margin_height) const
{
    if (config().skirt_loops == 0 || config().skirt_type != stPerObject || m_objects.empty())
        return std::make_tuple(0, 0);
    
    float max_layer_height    = *std::max_element(config().max_layer_height.values.begin(), config().max_layer_height.values.end());
    float object_skirt_witdh  = skirt_flow().width() + (config().skirt_loops - 1) * skirt_flow().spacing();
    float object_skirt_offset = 0;

    // From the outline of the object to the outer edge of its brim.
    auto widest_brim = [this]() {
        double widest = 0.;
        for (const PrintObject *object : m_objects)
            if (object->has_brim())
                if (const Polygon outline = object->model_object()->convex_hull_2d(object->trafo()); outline.points.size() >= 3)
                    if (const double brim_width = estimated_brim_width(*object, outline); brim_width > 0.)
                        widest = std::max(widest, brim_width + object->config().brim_object_gap.value);
        return float(widest);
    };

    if (is_all_objects_are_short())
        object_skirt_offset = config().skirt_distance + object_skirt_witdh;
    else if (config().draft_shield == dsEnabled || config().skirt_height * max_layer_height > config().nozzle_height - margin_height)
        // The head has to pass beside the whole width of a skirt this tall, which stands outside the object's brim.
        object_skirt_offset = widest_brim() + config().skirt_distance + (config().single_loop_draft_shield ? skirt_flow().width() : object_skirt_witdh);
    else if (config().skirt_distance + object_skirt_witdh > sequential_clearance_radius(config()) / 2)
        object_skirt_offset = (config().skirt_distance + object_skirt_witdh - sequential_clearance_radius(config()) / 2);
    else
        return std::make_tuple(0, 0);

    return std::make_tuple(object_skirt_offset, object_skirt_witdh);
}

DynamicConfig PrintStatistics::config() const
{
    DynamicConfig config;
    std::string normal_print_time = short_time(this->estimated_normal_print_time);
    std::string silent_print_time = short_time(this->estimated_silent_print_time);
    config.set_key_value("print_time", new ConfigOptionString(normal_print_time));
    config.set_key_value("normal_print_time", new ConfigOptionString(normal_print_time));
    config.set_key_value("silent_print_time", new ConfigOptionString(silent_print_time));
    config.set_key_value("used_filament",             new ConfigOptionFloat(this->total_used_filament / 1000.));
    config.set_key_value("extruded_volume",           new ConfigOptionFloat(this->total_extruded_volume));
    config.set_key_value("total_cost",                new ConfigOptionFloat(this->total_cost));
    config.set_key_value("total_toolchanges",         new ConfigOptionInt(this->total_toolchanges));
    config.set_key_value("total_weight",              new ConfigOptionFloat(this->total_weight));
    config.set_key_value("extruded_weight_total",     new ConfigOptionFloat(this->total_weight));
    config.set_key_value("extruded_volume_total",     new ConfigOptionFloat(this->total_extruded_volume));
    config.set_key_value("total_wipe_tower_cost",     new ConfigOptionFloat(this->total_wipe_tower_cost));
    config.set_key_value("total_wipe_tower_filament", new ConfigOptionFloat(this->total_wipe_tower_filament));
    config.set_key_value("initial_tool",              new ConfigOptionInt(static_cast<int>(this->initial_tool)));
    config.set_key_value("initial_extruder",          new ConfigOptionInt(static_cast<int>(this->initial_tool)));
    return config;
}

DynamicConfig PrintStatistics::placeholders()
{
    DynamicConfig config;
    for (const std::string key : {
        "print_time", "normal_print_time", "silent_print_time",
        "used_filament", "extruded_volume", "extruded_volume_total", "total_cost", "total_weight", "extruded_weight_total",
        "initial_tool", "initial_extruder", "total_toolchanges", "total_wipe_tower_cost", "total_wipe_tower_filament"})
        config.set_key_value(key, new ConfigOptionString(std::string("{") + key + "}"));
    return config;
}

std::string PrintStatistics::finalize_output_path(const std::string &path_in) const
{
    std::string final_path;
    try {
        boost::filesystem::path path(path_in);
        DynamicConfig cfg = this->config();
        PlaceholderParser pp;
        std::string new_stem = pp.process(path.stem().string(), 0, &cfg);
        final_path = (path.parent_path() / (new_stem + path.extension().string())).string();
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "Failed to apply the print statistics to the export file name: " << ex.what();
        final_path = path_in;
    }
    return final_path;
}

const std::string PrintStatistics::FilamentUsedG     = "filament used [g]";
const std::string PrintStatistics::FilamentUsedGMask = "; filament used [g] =";

const std::string PrintStatistics::TotalFilamentUsedG          = "total filament used [g]";
const std::string PrintStatistics::TotalFilamentUsedGMask      = "; total filament used [g] =";
const std::string PrintStatistics::TotalFilamentUsedGValueMask = "; total filament used [g] = %.2lf\n";

const std::string PrintStatistics::FilamentUsedCm3     = "filament used [cm3]";
const std::string PrintStatistics::FilamentUsedCm3Mask = "; filament used [cm3] =";

const std::string PrintStatistics::FilamentUsedMm     = "filament used [mm]";
const std::string PrintStatistics::FilamentUsedMmMask = "; filament used [mm] =";

const std::string PrintStatistics::FilamentCost     = "filament cost";
const std::string PrintStatistics::FilamentCostMask = "; filament cost =";

const std::string PrintStatistics::TotalFilamentCost          = "total filament cost";
const std::string PrintStatistics::TotalFilamentCostMask      = "; total filament cost =";
const std::string PrintStatistics::TotalFilamentCostValueMask = "; total filament cost = %.2lf\n";

const std::string PrintStatistics::TotalFilamentUsedWipeTower     = "total filament used for wipe tower [g]";
const std::string PrintStatistics::TotalFilamentUsedWipeTowerValueMask = "; total filament used for wipe tower [g] = %.2lf\n";


/*add json export/import related functions */
#define JSON_POLYGON_CONTOUR                "contour"
#define JSON_POLYGON_HOLES                  "holes"
#define JSON_POINTS                 "points"
#define JSON_EXPOLYGON              "expolygon"
#define JSON_ARC_FITTING            "arc_fitting"
#define JSON_OBJECT_NAME            "name"
#define JSON_IDENTIFY_ID          "identify_id"


#define JSON_LAYERS                  "layers"
#define JSON_SUPPORT_LAYERS                  "support_layers"
#define JSON_TREE_SUPPORT_LAYERS                  "tree_support_layers"
#define JSON_LAYER_REGIONS                  "layer_regions"
#define JSON_FIRSTLAYER_GROUPS                  "first_layer_groups"

#define JSON_FIRSTLAYER_GROUP_ID                  "group_id"
#define JSON_FIRSTLAYER_GROUP_VOLUME_IDS          "volume_ids"
#define JSON_FIRSTLAYER_GROUP_SLICES               "slices"

#define JSON_LAYER_PRINT_Z            "print_z"
#define JSON_LAYER_SLICE_Z            "slice_z"
#define JSON_LAYER_HEIGHT             "height"
#define JSON_LAYER_ID                  "layer_id"
#define JSON_LAYER_SLICED_POLYGONS    "sliced_polygons"
#define JSON_LAYER_SLLICED_BBOXES      "sliced_bboxes"
#define JSON_LAYER_OVERHANG_POLYGONS    "overhang_polygons"
#define JSON_LAYER_OVERHANG_BBOX       "overhang_bbox"

#define JSON_SUPPORT_LAYER_ISLANDS                  "support_islands"
#define JSON_SUPPORT_LAYER_FILLS                    "support_fills"
#define JSON_SUPPORT_LAYER_INTERFACE_ID             "interface_id"
#define JSON_SUPPORT_LAYER_TYPE                     "support_type"

#define JSON_LAYER_REGION_CONFIG_HASH             "config_hash"
#define JSON_LAYER_REGION_SLICES                  "slices"
#define JSON_LAYER_REGION_RAW_SLICES              "raw_slices"
//#define JSON_LAYER_REGION_ENTITIES                "entities"
#define JSON_LAYER_REGION_THIN_FILLS                  "thin_fills"
#define JSON_LAYER_REGION_FILL_EXPOLYGONS             "fill_expolygons"
#define JSON_LAYER_REGION_FILL_SURFACES               "fill_surfaces"
#define JSON_LAYER_REGION_FILL_NO_OVERLAP             "fill_no_overlap_expolygons"
#define JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES    "unsupported_bridge_edges"
#define JSON_LAYER_REGION_PERIMETERS                  "perimeters"
#define JSON_LAYER_REGION_FILLS                  "fills"



#define JSON_SURF_TYPE              "surface_type"
#define JSON_SURF_THICKNESS         "thickness"
#define JSON_SURF_THICKNESS_LAYER   "thickness_layers"
#define JSON_SURF_BRIDGE_ANGLE       "bridge_angle"
#define JSON_SURF_EXTRA_PERIMETERS   "extra_perimeters"

#define JSON_ARC_DATA                "arc_data"
#define JSON_ARC_START_INDEX         "start_index"
#define JSON_ARC_END_INDEX           "end_index"
#define JSON_ARC_PATH_TYPE           "path_type"

#define JSON_IS_ARC                  "is_arc"
#define JSON_ARC_LENGTH              "length"
#define JSON_ARC_ANGLE_RADIUS        "angle_radians"
#define JSON_ARC_POLAY_START_THETA   "polar_start_theta"
#define JSON_ARC_POLAY_END_THETA     "polar_end_theta"
#define JSON_ARC_START_POINT          "start_point"
#define JSON_ARC_END_POINT            "end_point"
#define JSON_ARC_DIRECTION            "direction"
#define JSON_ARC_RADIUS               "radius"
#define JSON_ARC_CENTER               "center"

//extrusions
#define JSON_EXTRUSION_ENTITY_TYPE             "entity_type"
#define JSON_EXTRUSION_NO_SORT                 "no_sort"
#define JSON_EXTRUSION_PRINT_BEFORE_WALLS      "print_before_walls"
#define JSON_EXTRUSION_LIGHT_WALL_BAND         "light_wall_band"
#define JSON_EXTRUSION_PATHS                   "paths"
#define JSON_EXTRUSION_ENTITIES                "entities"
#define JSON_EXTRUSION_TYPE_PATH               "path"
#define JSON_EXTRUSION_TYPE_MULTIPATH          "multipath"
#define JSON_EXTRUSION_TYPE_LOOP               "loop"
#define JSON_EXTRUSION_TYPE_COLLECTION         "collection"
#define JSON_EXTRUSION_POLYLINE                "polyline"
#define JSON_EXTRUSION_MM3_PER_MM              "mm3_per_mm"
#define JSON_EXTRUSION_WIDTH                   "width"
#define JSON_EXTRUSION_HEIGHT                  "height"
#define JSON_EXTRUSION_ROLE                    "role"
#define JSON_EXTRUSION_NO_EXTRUSION            "no_extrusion"
#define JSON_EXTRUSION_LOOP_ROLE               "loop_role"


static void to_json(json& j, const Points& p_s) {
    for (const Point& p : p_s)
    {
        j.push_back(p.x());
        j.push_back(p.y());
    }
}

static void to_json(json& j, const BoundingBox& bb) {
    j.push_back(bb.min.x());
    j.push_back(bb.min.y());
    j.push_back(bb.max.x());
    j.push_back(bb.max.y());
}

static void to_json(json& j, const ExPolygon& polygon) {
    json contour_json = json::array(), holes_json = json::array();

    //contour
    const Polygon& slice_contour =   polygon.contour;
    contour_json = slice_contour.points;
    j[JSON_POLYGON_CONTOUR] = std::move(contour_json);

    //holes
    const Polygons& slice_holes =   polygon.holes;
    for (const Polygon& hole_polyon : slice_holes)
    {
        json hole_json = json::array();
        hole_json =  hole_polyon.points;
        holes_json.push_back(std::move(hole_json));
    }
    j[JSON_POLYGON_HOLES] = std::move(holes_json);
}

static void to_json(json& j, const Surface& surf) {
    j[JSON_EXPOLYGON] = surf.expolygon;
    j[JSON_SURF_TYPE] = surf.surface_type;
    j[JSON_SURF_THICKNESS] = surf.thickness;
    j[JSON_SURF_THICKNESS_LAYER] = surf.thickness_layers;
    j[JSON_SURF_BRIDGE_ANGLE] = surf.bridge_angle;
    j[JSON_SURF_EXTRA_PERIMETERS] = surf.extra_perimeters;
}

static void to_json(json& j, const ArcSegment& arc_seg) {
    json start_point_json = json::array(), end_point_json = json::array(), center_point_json = json::array();
    j[JSON_IS_ARC] = arc_seg.is_arc;
    j[JSON_ARC_LENGTH] = arc_seg.length;
    j[JSON_ARC_ANGLE_RADIUS] = arc_seg.angle_radians;
    j[JSON_ARC_POLAY_START_THETA] = arc_seg.polar_start_theta;
    j[JSON_ARC_POLAY_END_THETA] = arc_seg.polar_end_theta;
    start_point_json.push_back(arc_seg.start_point.x());
    start_point_json.push_back(arc_seg.start_point.y());
    j[JSON_ARC_START_POINT] = std::move(start_point_json);
    end_point_json.push_back(arc_seg.end_point.x());
    end_point_json.push_back(arc_seg.end_point.y());
    j[JSON_ARC_END_POINT] = std::move(end_point_json);
    j[JSON_ARC_DIRECTION] = arc_seg.direction;
    j[JSON_ARC_RADIUS] = arc_seg.radius;
    center_point_json.push_back(arc_seg.center.x());
    center_point_json.push_back(arc_seg.center.y());
    j[JSON_ARC_CENTER] = std::move(center_point_json);
}


static void to_json(json& j, const Polyline& poly_line) {
    json points_json = json::array(), fittings_json = json::array();
    points_json = poly_line.points;

    j[JSON_POINTS] = std::move(points_json);
    for (const PathFittingData& path_fitting : poly_line.fitting_result)
    {
        json fitting_json;
        fitting_json[JSON_ARC_START_INDEX] = path_fitting.start_point_index;
        fitting_json[JSON_ARC_END_INDEX] = path_fitting.end_point_index;
        fitting_json[JSON_ARC_PATH_TYPE] = path_fitting.path_type;
        if (path_fitting.arc_data.is_arc)
            fitting_json[JSON_ARC_DATA] = path_fitting.arc_data;

        fittings_json.push_back(std::move(fitting_json));
    }
    j[JSON_ARC_FITTING] = fittings_json;
}

static void to_json(json& j, const ExtrusionPath& extrusion_path) {
    j[JSON_EXTRUSION_POLYLINE] = extrusion_path.polyline;
    j[JSON_EXTRUSION_MM3_PER_MM] = extrusion_path.mm3_per_mm;
    j[JSON_EXTRUSION_WIDTH] = extrusion_path.width;
    j[JSON_EXTRUSION_HEIGHT] = extrusion_path.height;
    j[JSON_EXTRUSION_ROLE] = extrusion_path.role();
    j[JSON_EXTRUSION_NO_EXTRUSION] = extrusion_path.is_force_no_extrusion();
}

static bool convert_extrusion_to_json(json& entity_json, json& entity_paths_json, const ExtrusionEntity* extrusion_entity) {
    std::string path_type;
    const ExtrusionPath* path = NULL;
    const ExtrusionMultiPath* multipath = NULL;
    const ExtrusionLoop* loop = NULL;
    const ExtrusionEntityCollection* collection = dynamic_cast<const ExtrusionEntityCollection*>(extrusion_entity);

    if (!collection)
        path = dynamic_cast<const ExtrusionPath*>(extrusion_entity);

    if (!collection && !path)
        multipath = dynamic_cast<const ExtrusionMultiPath*>(extrusion_entity);

    if (!collection && !path && !multipath)
        loop = dynamic_cast<const ExtrusionLoop*>(extrusion_entity);

    path_type = path?JSON_EXTRUSION_TYPE_PATH:(multipath?JSON_EXTRUSION_TYPE_MULTIPATH:(loop?JSON_EXTRUSION_TYPE_LOOP:JSON_EXTRUSION_TYPE_COLLECTION));
    if (path_type.empty()) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":invalid extrusion path type Found");
        return false;
    }

    entity_json[JSON_EXTRUSION_ENTITY_TYPE] = path_type;

    if (path) {
        json entity_path_json = *path;
        entity_paths_json.push_back(std::move(entity_path_json));
    }
    else if (multipath) {
        for (const ExtrusionPath& extrusion_path : multipath->paths)
        {
            json entity_path_json = extrusion_path;
            entity_paths_json.push_back(std::move(entity_path_json));
        }
    }
    else if (loop) {
        entity_json[JSON_EXTRUSION_LOOP_ROLE] = loop->loop_role();
        for (const ExtrusionPath& extrusion_path : loop->paths)
        {
            json entity_path_json = extrusion_path;
            entity_paths_json.push_back(std::move(entity_path_json));
        }
    }
    else {
        //recursive collections
        entity_json[JSON_EXTRUSION_NO_SORT] = collection->no_sort;
        entity_json[JSON_EXTRUSION_PRINT_BEFORE_WALLS] = collection->print_before_walls;
        if (collection->light_wall_band)
            entity_json[JSON_EXTRUSION_LIGHT_WALL_BAND] = true;
        for (const ExtrusionEntity* recursive_extrusion_entity : collection->entities) {
            json recursive_entity_json, recursive_entity_paths_json = json::array();
            bool ret = convert_extrusion_to_json(recursive_entity_json, recursive_entity_paths_json, recursive_extrusion_entity);
            if (!ret) {
                continue;
            }
            entity_paths_json.push_back(std::move(recursive_entity_json));
        }
    }

    if (collection)
        entity_json[JSON_EXTRUSION_ENTITIES] = std::move(entity_paths_json);
    else
        entity_json[JSON_EXTRUSION_PATHS] = std::move(entity_paths_json);
    return true;
}

static void to_json(json& j, const LayerRegion& layer_region) {
    json unsupported_bridge_edges_json = json::array(), slices_surfaces_json = json::array(), raw_slices_json = json::array(), thin_fills_json, thin_fill_entities_json = json::array();
    json fill_expolygons_json = json::array(), fill_no_overlap_expolygons_json = json::array(), fill_surfaces_json = json::array(), perimeters_json, perimeter_entities_json = json::array(), fills_json, fill_entities_json = json::array();

    j[JSON_LAYER_REGION_CONFIG_HASH] = layer_region.region().config_hash();
    //slices
    for (const Surface& slice_surface : layer_region.slices.surfaces) {
        json surface_json = slice_surface;
        slices_surfaces_json.push_back(std::move(surface_json));
    }
    j.push_back({JSON_LAYER_REGION_SLICES, std::move(slices_surfaces_json)});

    //raw_slices
    for (const ExPolygon& raw_slice_explogyon : layer_region.raw_slices) {
        json raw_polygon_json = raw_slice_explogyon;

        raw_slices_json.push_back(std::move(raw_polygon_json));
    }
    j.push_back({JSON_LAYER_REGION_RAW_SLICES, std::move(raw_slices_json)});

    //thin fills
    thin_fills_json[JSON_EXTRUSION_NO_SORT] = layer_region.thin_fills.no_sort;
    thin_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.thin_fills.entities) {
        json thinfills_entity_json, thinfill_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(thinfills_entity_json, thinfill_entity_paths_json, extrusion_entity);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":error found at print_z %1%") % layer_region.layer()->print_z;
            continue;
        }

        thin_fill_entities_json.push_back(std::move(thinfills_entity_json));
    }
    thin_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(thin_fill_entities_json);
    j.push_back({JSON_LAYER_REGION_THIN_FILLS, std::move(thin_fills_json)});

    //fill_expolygons
    for (const ExPolygon& fill_expolygon : layer_region.fill_expolygons) {
        json fill_expolygon_json = fill_expolygon;

        fill_expolygons_json.push_back(std::move(fill_expolygon_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_EXPOLYGONS, std::move(fill_expolygons_json)});

    //fill_surfaces
    for (const Surface& fill_surface : layer_region.fill_surfaces.surfaces) {
        json surface_json = fill_surface;
        fill_surfaces_json.push_back(std::move(surface_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_SURFACES, std::move(fill_surfaces_json)});

    //fill_no_overlap_expolygons
    for (const ExPolygon& fill_no_overlap_expolygon : layer_region.fill_no_overlap_expolygons) {
        json fill_no_overlap_expolygon_json = fill_no_overlap_expolygon;

        fill_no_overlap_expolygons_json.push_back(std::move(fill_no_overlap_expolygon_json));
    }
    j.push_back({JSON_LAYER_REGION_FILL_NO_OVERLAP, std::move(fill_no_overlap_expolygons_json)});

    //unsupported_bridge_edges
    for (const Polyline& poly_line : layer_region.unsupported_bridge_edges)
    {
        json polyline_json = poly_line;

        unsupported_bridge_edges_json.push_back(std::move(polyline_json));
    }
    j.push_back({JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES, std::move(unsupported_bridge_edges_json)});

    //perimeters
    perimeters_json[JSON_EXTRUSION_NO_SORT] = layer_region.perimeters.no_sort;
    perimeters_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.perimeters.entities) {
        json perimeters_entity_json, perimeters_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(perimeters_entity_json, perimeters_entity_paths_json, extrusion_entity);
        if (!ret)
            continue;

        perimeter_entities_json.push_back(std::move(perimeters_entity_json));
    }
    perimeters_json[JSON_EXTRUSION_ENTITIES] = std::move(perimeter_entities_json);
    j.push_back({JSON_LAYER_REGION_PERIMETERS, std::move(perimeters_json)});

    //fills
    fills_json[JSON_EXTRUSION_NO_SORT] = layer_region.fills.no_sort;
    fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
    for (const ExtrusionEntity* extrusion_entity : layer_region.fills.entities) {
        json fill_entity_json, fill_entity_paths_json = json::array();
        bool ret = convert_extrusion_to_json(fill_entity_json, fill_entity_paths_json, extrusion_entity);
        if (!ret)
            continue;

        fill_entities_json.push_back(std::move(fill_entity_json));
    }
    fills_json[JSON_EXTRUSION_ENTITIES] = std::move(fill_entities_json);
    j.push_back({JSON_LAYER_REGION_FILLS, std::move(fills_json)});

    return;
}

static void to_json(json& j, const groupedVolumeSlices& first_layer_group) {
    json volumes_json = json::array(), slices_json = json::array();
    j[JSON_FIRSTLAYER_GROUP_ID] = first_layer_group.groupId;

    for (const ObjectID& obj_id : first_layer_group.volume_ids)
    {
        volumes_json.push_back(obj_id.id);
    }
    j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS] = std::move(volumes_json);

    for (const ExPolygon& slice_expolygon : first_layer_group.slices) {
        json slice_expolygon_json = slice_expolygon;

        slices_json.push_back(std::move(slice_expolygon_json));
    }
    j[JSON_FIRSTLAYER_GROUP_SLICES] = std::move(slices_json);
}

//load apis from json
static void from_json(const json& j, Points& p_s) {
    int array_size = j.size();
    for (int index = 0; index < array_size/2; index++)
    {
        coord_t x = j[2*index], y = j[2*index+1];
        Point p(x, y);
        p_s.push_back(std::move(p));
    }
    return;
}

static void from_json(const json& j, BoundingBox& bbox) {
    bbox.min[0] = j[0];
    bbox.min[1] = j[1];
    bbox.max[0] = j[2];
    bbox.max[1] = j[3];
    bbox.defined = true;

    return;
}

static void from_json(const json& j, ExPolygon& polygon) {
    polygon.contour.points = j[JSON_POLYGON_CONTOUR];

    int holes_count = j[JSON_POLYGON_HOLES].size();
    for (int holes_index = 0; holes_index < holes_count; holes_index++)
    {
        Polygon poly;

        poly.points = j[JSON_POLYGON_HOLES][holes_index];
        polygon.holes.push_back(std::move(poly));
    }
    return;
}

static void from_json(const json& j, Surface& surf) {
    surf.expolygon = j[JSON_EXPOLYGON];
    surf.surface_type = j[JSON_SURF_TYPE];
    surf.thickness = j[JSON_SURF_THICKNESS];
    surf.thickness_layers = j[JSON_SURF_THICKNESS_LAYER];
    surf.bridge_angle = j[JSON_SURF_BRIDGE_ANGLE];
    surf.extra_perimeters = j[JSON_SURF_EXTRA_PERIMETERS];

    return;
}

static void from_json(const json& j, ArcSegment& arc_seg) {
    arc_seg.is_arc = j[JSON_IS_ARC];
    arc_seg.length = j[JSON_ARC_LENGTH];
    arc_seg.angle_radians = j[JSON_ARC_ANGLE_RADIUS];
    arc_seg.polar_start_theta = j[JSON_ARC_POLAY_START_THETA];
    arc_seg.polar_end_theta = j[JSON_ARC_POLAY_END_THETA];
    arc_seg.start_point.x() = j[JSON_ARC_START_POINT][0];
    arc_seg.start_point.y() = j[JSON_ARC_START_POINT][1];
    arc_seg.end_point.x() = j[JSON_ARC_END_POINT][0];
    arc_seg.end_point.y() = j[JSON_ARC_END_POINT][1];
    arc_seg.direction = j[JSON_ARC_DIRECTION];
    arc_seg.radius    = j[JSON_ARC_RADIUS];
    arc_seg.center.x() = j[JSON_ARC_CENTER][0];
    arc_seg.center.y() = j[JSON_ARC_CENTER][1];

    return;
}


static void from_json(const json& j, Polyline& poly_line) {
    poly_line.points = j[JSON_POINTS];

    int arc_fitting_count = j[JSON_ARC_FITTING].size();
    for (int arc_fitting_index = 0; arc_fitting_index < arc_fitting_count; arc_fitting_index++)
    {
        const json& fitting_json = j[JSON_ARC_FITTING][arc_fitting_index];
        PathFittingData path_fitting;
        path_fitting.start_point_index = fitting_json[JSON_ARC_START_INDEX];
        path_fitting.end_point_index = fitting_json[JSON_ARC_END_INDEX];
        path_fitting.path_type = fitting_json[JSON_ARC_PATH_TYPE];

        if (fitting_json.contains(JSON_ARC_DATA)) {
            path_fitting.arc_data = fitting_json[JSON_ARC_DATA];
        }

        poly_line.fitting_result.push_back(std::move(path_fitting));
    }
    return;
}

static void from_json(const json& j, ExtrusionPath& extrusion_path) {
    extrusion_path.polyline               =    j[JSON_EXTRUSION_POLYLINE];
    extrusion_path.mm3_per_mm             =    j[JSON_EXTRUSION_MM3_PER_MM];
    extrusion_path.width                  =    j[JSON_EXTRUSION_WIDTH];
    extrusion_path.height                 =    j[JSON_EXTRUSION_HEIGHT];
    extrusion_path.set_extrusion_role(j[JSON_EXTRUSION_ROLE]);
    extrusion_path.set_force_no_extrusion(j[JSON_EXTRUSION_NO_EXTRUSION]);
}

static bool convert_extrusion_from_json(const json& entity_json, ExtrusionEntityCollection& entity_collection) {
    std::string path_type = entity_json[JSON_EXTRUSION_ENTITY_TYPE];
    bool ret = false;

    if (path_type == JSON_EXTRUSION_TYPE_PATH) {
        ExtrusionPath* path = new ExtrusionPath();
        if (!path) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionPath");
            return false;
        }
        *path = entity_json[JSON_EXTRUSION_PATHS][0];
        entity_collection.entities.push_back(path);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_MULTIPATH) {
        ExtrusionMultiPath* multipath = new ExtrusionMultiPath();
        if (!multipath) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionMultiPath");
            return false;
        }
        int paths_count = entity_json[JSON_EXTRUSION_PATHS].size();
        for (int path_index = 0; path_index < paths_count; path_index++)
        {
            ExtrusionPath path;
            path = entity_json[JSON_EXTRUSION_PATHS][path_index];
            multipath->paths.push_back(std::move(path));
        }
        entity_collection.entities.push_back(multipath);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_LOOP) {
        ExtrusionLoop* loop = new ExtrusionLoop();
        if (!loop) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionLoop");
            return false;
        }
        loop->set_loop_role(entity_json[JSON_EXTRUSION_LOOP_ROLE]);
        int paths_count = entity_json[JSON_EXTRUSION_PATHS].size();
        for (int path_index = 0; path_index < paths_count; path_index++)
        {
            ExtrusionPath path;
            path = entity_json[JSON_EXTRUSION_PATHS][path_index];
            loop->paths.push_back(std::move(path));
        }
        entity_collection.entities.push_back(loop);
    }
    else if (path_type == JSON_EXTRUSION_TYPE_COLLECTION) {
        ExtrusionEntityCollection* collection = new ExtrusionEntityCollection();
        if (!collection) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": oom when new ExtrusionEntityCollection");
            return false;
        }
        collection->no_sort = entity_json[JSON_EXTRUSION_NO_SORT];
        collection->print_before_walls = entity_json.value(JSON_EXTRUSION_PRINT_BEFORE_WALLS, false);
        collection->light_wall_band = entity_json.value(JSON_EXTRUSION_LIGHT_WALL_BAND, false);
        int entities_count = entity_json[JSON_EXTRUSION_ENTITIES].size();
        for (int entity_index = 0; entity_index < entities_count; entity_index++)
        {
            const json& entity_item_json = entity_json[JSON_EXTRUSION_ENTITIES][entity_index];
            ret = convert_extrusion_from_json(entity_item_json, *collection);
            if (!ret) {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": convert_extrusion_from_json failed");
                return false;
            }
        }
        entity_collection.entities.push_back(collection);
    }
    else {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": unknown path type %1%")%path_type;
        return false;
    }

    return true;
}

static void convert_layer_region_from_json(const json& j, LayerRegion& layer_region) {
    //slices
    int slices_count = j[JSON_LAYER_REGION_SLICES].size();
    for (int slices_index = 0; slices_index < slices_count; slices_index++)
    {
        Surface surface;

        surface = j[JSON_LAYER_REGION_SLICES][slices_index];
        layer_region.slices.surfaces.push_back(std::move(surface));
    }

    //raw_slices
    int raw_slices_count = j[JSON_LAYER_REGION_RAW_SLICES].size();
    for (int raw_slices_index = 0; raw_slices_index < raw_slices_count; raw_slices_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_RAW_SLICES][raw_slices_index];
        layer_region.raw_slices.push_back(std::move(polygon));
    }

    //thin fills
    layer_region.thin_fills.no_sort = j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_NO_SORT];
    int thinfills_entities_count = j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_ENTITIES].size();
    for (int thinfills_entities_index = 0; thinfills_entities_index < thinfills_entities_count; thinfills_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_THIN_FILLS][JSON_EXTRUSION_ENTITIES][thinfills_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.thin_fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(":error parsing thin_fills found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing thin_fills at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    //fill_expolygons
    int fill_expolygons_count = j[JSON_LAYER_REGION_FILL_EXPOLYGONS].size();
    for (int fill_expolygons_index = 0; fill_expolygons_index < fill_expolygons_count; fill_expolygons_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_FILL_EXPOLYGONS][fill_expolygons_index];
        layer_region.fill_expolygons.push_back(std::move(polygon));
    }

    //fill_surfaces
    int fill_surfaces_count = j[JSON_LAYER_REGION_FILL_SURFACES].size();
    for (int fill_surfaces_index = 0; fill_surfaces_index < fill_surfaces_count; fill_surfaces_index++)
    {
        Surface surface;

        surface = j[JSON_LAYER_REGION_FILL_SURFACES][fill_surfaces_index];
        layer_region.fill_surfaces.surfaces.push_back(std::move(surface));
    }

    //fill_no_overlap_expolygons
    int fill_no_overlap_expolygons_count = j[JSON_LAYER_REGION_FILL_NO_OVERLAP].size();
    for (int fill_no_overlap_expolygons_index = 0; fill_no_overlap_expolygons_index < fill_no_overlap_expolygons_count; fill_no_overlap_expolygons_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_LAYER_REGION_FILL_NO_OVERLAP][fill_no_overlap_expolygons_index];
        layer_region.fill_no_overlap_expolygons.push_back(std::move(polygon));
    }

    //unsupported_bridge_edges
    int unsupported_bridge_edges_count = j[JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES].size();
    for (int unsupported_bridge_edges_index = 0; unsupported_bridge_edges_index < unsupported_bridge_edges_count; unsupported_bridge_edges_index++)
    {
        Polyline polyline;

        polyline = j[JSON_LAYER_REGION_UNSUPPORTED_BRIDGE_EDGES][unsupported_bridge_edges_index];
        layer_region.unsupported_bridge_edges.push_back(std::move(polyline));
    }

    //perimeters
    layer_region.perimeters.no_sort = j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_NO_SORT];
    int perimeters_entities_count = j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_ENTITIES].size();
    for (int perimeters_entities_index = 0; perimeters_entities_index < perimeters_entities_count; perimeters_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_PERIMETERS][JSON_EXTRUSION_ENTITIES][perimeters_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.perimeters);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing perimeters found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing perimeters at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    //fills
    layer_region.fills.no_sort = j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_NO_SORT];
    int fills_entities_count = j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_ENTITIES].size();
    for (int fills_entities_index = 0; fills_entities_index < fills_entities_count; fills_entities_index++)
    {
        const json& extrusion_entity_json =  j[JSON_LAYER_REGION_FILLS][JSON_EXTRUSION_ENTITIES][fills_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, layer_region.fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing fills found at layer %1%, print_z %2%") %layer_region.layer()->id() %layer_region.layer()->print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing fills at layer %zd, print_z %f", layer_region.layer()->id(), layer_region.layer()->print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    return;
}


void extract_layer(const json& layer_json, Layer& layer) {
    //slice_polygons
    int slice_polygons_count = layer_json[JSON_LAYER_SLICED_POLYGONS].size();
    for (int polygon_index = 0; polygon_index < slice_polygons_count; polygon_index++)
    {
        ExPolygon polygon;

        polygon = layer_json[JSON_LAYER_SLICED_POLYGONS][polygon_index];
        layer.lslices.push_back(std::move(polygon));
    }

    //slice_bboxes
    int sliced_bboxes_count = layer_json[JSON_LAYER_SLLICED_BBOXES].size();
    for (int bbox_index = 0; bbox_index < sliced_bboxes_count; bbox_index++)
    {
        BoundingBox bbox;

        bbox = layer_json[JSON_LAYER_SLLICED_BBOXES][bbox_index];
        layer.lslices_bboxes.push_back(std::move(bbox));
    }

    //overhang_polygons
    int overhang_polygons_count = layer_json[JSON_LAYER_OVERHANG_POLYGONS].size();
    for (int polygon_index = 0; polygon_index < overhang_polygons_count; polygon_index++)
    {
        ExPolygon polygon;

        polygon = layer_json[JSON_LAYER_OVERHANG_POLYGONS][polygon_index];
        layer.loverhangs.push_back(std::move(polygon));
    }

    //overhang_box
    layer.loverhangs_bbox = layer_json[JSON_LAYER_OVERHANG_BBOX];

    //layer_regions
    int layer_region_count = layer.region_count();
    for (int layer_region_index = 0; layer_region_index < layer_region_count; layer_region_index++)
    {
        LayerRegion* layer_region = layer.get_region(layer_region_index);
        const json& layer_region_json = layer_json[JSON_LAYER_REGIONS][layer_region_index];
        convert_layer_region_from_json(layer_region_json, *layer_region);

        //LayerRegion layer_region = layer_json[JSON_LAYER_REGIONS][layer_region_index];
    }

    return;
}

void extract_support_layer(const json& support_layer_json, SupportLayer& support_layer) {
    extract_layer(support_layer_json, support_layer);

    support_layer.support_type = support_layer_json[JSON_SUPPORT_LAYER_TYPE];
    //support_islands
    int islands_count = support_layer_json[JSON_SUPPORT_LAYER_ISLANDS].size();
    for (int islands_index = 0; islands_index < islands_count; islands_index++)
    {
        ExPolygon polygon;

        polygon = support_layer_json[JSON_SUPPORT_LAYER_ISLANDS][islands_index];
        support_layer.support_islands.push_back(std::move(polygon));
    }

    //support_fills
    support_layer.support_fills.no_sort = support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_NO_SORT];
    int support_fills_entities_count = support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_ENTITIES].size();
    for (int support_fills_entities_index = 0; support_fills_entities_index < support_fills_entities_count; support_fills_entities_index++)
    {
        const json& extrusion_entity_json =  support_layer_json[JSON_SUPPORT_LAYER_FILLS][JSON_EXTRUSION_ENTITIES][support_fills_entities_index];
        bool ret = convert_extrusion_from_json(extrusion_entity_json, support_layer.support_fills);
        if (!ret) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": error parsing fills found at support_layer %1%, print_z %2%")%support_layer.id() %support_layer.print_z;
            char error_buf[1024];
            ::sprintf(error_buf, "Error while parsing fills at support_layer %zd, print_z %f", support_layer.id(), support_layer.print_z);
            throw Slic3r::FileIOError(error_buf);
        }
    }

    return;
}

static void from_json(const json& j, groupedVolumeSlices& firstlayer_group)
{
    firstlayer_group.groupId               =   j[JSON_FIRSTLAYER_GROUP_ID];

    int volume_count = j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS].size();
    for (int volume_index = 0; volume_index < volume_count; volume_index++)
    {
        ObjectID obj_id;

        obj_id.id = j[JSON_FIRSTLAYER_GROUP_VOLUME_IDS][volume_index];
        firstlayer_group.volume_ids.push_back(std::move(obj_id));
    }

    int slices_count = j[JSON_FIRSTLAYER_GROUP_SLICES].size();
    for (int slice_index = 0; slice_index < slices_count; slice_index++)
    {
        ExPolygon polygon;

        polygon = j[JSON_FIRSTLAYER_GROUP_SLICES][slice_index];
        firstlayer_group.slices.push_back(std::move(polygon));
    }
}

int Print::export_cached_data(const std::string& directory, bool with_space)
{
    int ret = 0;
    boost::filesystem::path directory_path(directory);

    auto convert_layer_to_json = [](json& layer_json, const Layer* layer) {
        json slice_polygons_json = json::array(), slice_bboxs_json = json::array(), overhang_polygons_json = json::array(), layer_regions_json = json::array();
        layer_json[JSON_LAYER_PRINT_Z] = layer->print_z;
        layer_json[JSON_LAYER_HEIGHT] = layer->height;
        layer_json[JSON_LAYER_SLICE_Z] = layer->slice_z;
        layer_json[JSON_LAYER_ID] = layer->id();
        //layer_json["slicing_errors"] = layer->slicing_errors;

        //sliced_polygons
        for (const ExPolygon& slice_polygon : layer->lslices) {
            json slice_polygon_json = slice_polygon;
            slice_polygons_json.push_back(std::move(slice_polygon_json));
        }
        layer_json[JSON_LAYER_SLICED_POLYGONS] = std::move(slice_polygons_json);

        //sliced_bbox
        for (const BoundingBox& slice_bbox : layer->lslices_bboxes) {
            json bbox_json = json::array();

            bbox_json = slice_bbox;
            slice_bboxs_json.push_back(std::move(bbox_json));
        }
        layer_json[JSON_LAYER_SLLICED_BBOXES] = std::move(slice_bboxs_json);

        //overhang_polygons
        for (const ExPolygon& overhang_polygon : layer->loverhangs) {
            json overhang_polygon_json = overhang_polygon;
            overhang_polygons_json.push_back(std::move(overhang_polygon_json));
        }
        layer_json[JSON_LAYER_OVERHANG_POLYGONS] = std::move(overhang_polygons_json);

        //overhang_box
        layer_json[JSON_LAYER_OVERHANG_BBOX] = layer->loverhangs_bbox;

        for (const LayerRegion *layer_region : layer->regions()) {
            json region_json = *layer_region;

            layer_regions_json.push_back(std::move(region_json));
        }
        layer_json[JSON_LAYER_REGIONS] = std::move(layer_regions_json);

        return;
    };

    //firstly clear this directory
    if (fs::exists(directory_path)) {
        fs::remove_all(directory_path);
    }
    try {
        if (!fs::create_directory(directory_path)) {
            BOOST_LOG_TRIVIAL(error) << boost::format("create directory %1% failed")%directory;
            return CLI_EXPORT_CACHE_DIRECTORY_CREATE_FAILED;
        }
    }
    catch (...)
    {
        BOOST_LOG_TRIVIAL(error) << boost::format("create directory %1% failed")%directory;
        return CLI_EXPORT_CACHE_DIRECTORY_CREATE_FAILED;
    }

    int count = 0;
    std::vector<std::string> filename_vector;
    std::vector<json> json_vector;
    for (PrintObject *obj : m_objects) {
        const ModelObject* model_obj = obj->model_object();
        if (obj->get_shared_object()) {
            BOOST_LOG_TRIVIAL(info) << boost::format("shared object %1%, skip directly")%model_obj->name;
            continue;
        }

        const PrintInstance &print_instance = obj->instances()[0];
        const ModelInstance *model_instance = print_instance.model_instance;
        size_t identify_id = (model_instance->loaded_id > 0)?model_instance->loaded_id: model_instance->id().id;
        std::string file_name = directory +"/obj_"+std::to_string(identify_id)+".json";

        BOOST_LOG_TRIVIAL(info) << boost::format("begin to dump object %1%, identify_id %2% to %3%")%model_obj->name %identify_id %file_name;

        try {
            json root_json, layers_json = json::array(), support_layers_json = json::array(), first_layer_groups = json::array();

            root_json[JSON_OBJECT_NAME] = model_obj->name;
            root_json[JSON_IDENTIFY_ID] = identify_id;

            //export the layers
            std::vector<json> layers_json_vector(obj->layer_count());
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->layer_count()),
                [&layers_json_vector, obj, convert_layer_to_json](const tbb::blocked_range<size_t>& layer_range) {
                    for (size_t layer_index = layer_range.begin(); layer_index < layer_range.end(); ++ layer_index) {
                        const Layer *layer = obj->get_layer(layer_index);
                        json layer_json;
                        convert_layer_to_json(layer_json, layer);
                        layers_json_vector[layer_index] = std::move(layer_json);
                    }
                }
            );
            for (int l_index = 0; l_index < layers_json_vector.size(); l_index++) {
                layers_json.push_back(std::move(layers_json_vector[l_index]));
            }
            layers_json_vector.clear();
            /*for (const Layer *layer : obj->layers()) {
                // for each layer
                json layer_json;

                convert_layer_to_json(layer_json, layer);

                layers_json.push_back(std::move(layer_json));
            }*/

            root_json[JSON_LAYERS] = std::move(layers_json);

            //export the support layers
            std::vector<json> support_layers_json_vector(obj->support_layer_count());
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->support_layer_count()),
                [&support_layers_json_vector, obj, convert_layer_to_json](const tbb::blocked_range<size_t>& support_layer_range) {
                    for (size_t s_layer_index = support_layer_range.begin(); s_layer_index < support_layer_range.end(); ++ s_layer_index) {
                        const SupportLayer *support_layer = obj->get_support_layer(s_layer_index);
                        json support_layer_json, support_islands_json = json::array(), support_fills_json, supportfills_entities_json = json::array();

                        convert_layer_to_json(support_layer_json, support_layer);

                        support_layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID] = support_layer->interface_id();
                        support_layer_json[JSON_SUPPORT_LAYER_TYPE] = support_layer->support_type;

                        //support_islands
                        for (const ExPolygon& support_island : support_layer->support_islands) {
                            json support_island_json = support_island;
                            support_islands_json.push_back(std::move(support_island_json));
                        }
                        support_layer_json[JSON_SUPPORT_LAYER_ISLANDS] = std::move(support_islands_json);

                        //support_fills
                        support_fills_json[JSON_EXTRUSION_NO_SORT] = support_layer->support_fills.no_sort;
                        support_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
                        for (const ExtrusionEntity* extrusion_entity : support_layer->support_fills.entities) {
                            json supportfill_entity_json, supportfill_entity_paths_json = json::array();
                            bool ret = convert_extrusion_to_json(supportfill_entity_json, supportfill_entity_paths_json, extrusion_entity);
                            if (!ret)
                                continue;

                            supportfills_entities_json.push_back(std::move(supportfill_entity_json));
                        }
                        support_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(supportfills_entities_json);
                        support_layer_json[JSON_SUPPORT_LAYER_FILLS] = std::move(support_fills_json);

                        support_layers_json_vector[s_layer_index] = std::move(support_layer_json);
                    }
                }
            );
            for (int s_index = 0; s_index < support_layers_json_vector.size(); s_index++) {
                support_layers_json.push_back(std::move(support_layers_json_vector[s_index]));
            }
            support_layers_json_vector.clear();

            /*for (const SupportLayer *support_layer : obj->support_layers()) {
                json support_layer_json, support_islands_json = json::array(), support_fills_json, supportfills_entities_json = json::array();

                convert_layer_to_json(support_layer_json, support_layer);

                support_layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID] = support_layer->interface_id();

                //support_islands
                for (const ExPolygon& support_island : support_layer->support_islands.expolygons) {
                    json support_island_json = support_island;
                    support_islands_json.push_back(std::move(support_island_json));
                }
                support_layer_json[JSON_SUPPORT_LAYER_ISLANDS] = std::move(support_islands_json);

                //support_fills
                support_fills_json[JSON_EXTRUSION_NO_SORT] = support_layer->support_fills.no_sort;
                support_fills_json[JSON_EXTRUSION_ENTITY_TYPE] = JSON_EXTRUSION_TYPE_COLLECTION;
                for (const ExtrusionEntity* extrusion_entity : support_layer->support_fills.entities) {
                    json supportfill_entity_json, supportfill_entity_paths_json = json::array();
                    bool ret = convert_extrusion_to_json(supportfill_entity_json, supportfill_entity_paths_json, extrusion_entity);
                    if (!ret)
                        continue;

                    supportfills_entities_json.push_back(std::move(supportfill_entity_json));
                }
                support_fills_json[JSON_EXTRUSION_ENTITIES] = std::move(supportfills_entities_json);
                support_layer_json[JSON_SUPPORT_LAYER_FILLS] = std::move(support_fills_json);

                support_layers_json.push_back(std::move(support_layer_json));
            } // for each layer*/
            root_json[JSON_SUPPORT_LAYERS] = std::move(support_layers_json);

            const std::vector<groupedVolumeSlices> &first_layer_obj_groups =  obj->firstLayerObjGroups();
            for (size_t s_group_index = 0; s_group_index < first_layer_obj_groups.size(); ++ s_group_index) {
                groupedVolumeSlices group = first_layer_obj_groups[s_group_index];

                //convert the id
                for (ObjectID& obj_id : group.volume_ids)
                {
                    const ModelVolume* currentModelVolumePtr = nullptr;
                    //BBS: support shared object logic
                    const PrintObject* shared_object = obj->get_shared_object();
                    if (!shared_object)
                        shared_object = obj;
                    const ModelVolumePtrs& volumes_ptr = shared_object->model_object()->volumes;
                    size_t volume_count = volumes_ptr.size();
                    for (size_t index = 0; index < volume_count; index ++) {
                        currentModelVolumePtr = volumes_ptr[index];
                        if (currentModelVolumePtr->id() == obj_id) {
                            obj_id.id = index;
                            break;
                        }
                    }
                }

                json first_layer_group_json;

                first_layer_group_json = group;
                first_layer_groups.push_back(std::move(first_layer_group_json));
            }
            root_json[JSON_FIRSTLAYER_GROUPS] = std::move(first_layer_groups);

            filename_vector.push_back(file_name);
            json_vector.push_back(std::move(root_json));
            /*boost::nowide::ofstream c;
            c.open(file_name, std::ios::out | std::ios::trunc);
            if (with_space)
                c << std::setw(4) << root_json << std::endl;
            else
                c << root_json.dump(0) << std::endl;
            c.close();*/
            count ++;
            BOOST_LOG_TRIVIAL(info) << boost::format("will dump object %1%'s json to %2%.")%model_obj->name%file_name;
        }
        catch(std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": save to "<<file_name<<" got a generic exception, reason = " << err.what();
            ret = CLI_EXPORT_CACHE_WRITE_FAILED;
        }
    }

    boost::mutex mutex;
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, filename_vector.size()),
        [filename_vector, &json_vector, with_space, &ret, &mutex](const tbb::blocked_range<size_t>& output_range) {
            for (size_t object_index = output_range.begin(); object_index < output_range.end(); ++ object_index) {
                try {
                    boost::nowide::ofstream c;
                    c.open(filename_vector[object_index], std::ios::out | std::ios::trunc);
                    if (with_space)
                        c << std::setw(4) << json_vector[object_index] << std::endl;
                    else
                        c << json_vector[object_index].dump(0) << std::endl;
                    c.close();
                }
                catch(std::exception &err) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": save to "<<filename_vector[object_index]<<" got a generic exception, reason = " << err.what();
                    boost::unique_lock l(mutex);
                    ret = CLI_EXPORT_CACHE_WRITE_FAILED;
                }
            }
        }
    );

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": total printobject count %1%, saved %2%, ret=%3%")%m_objects.size() %count %ret;
    return ret;
}


int Print::load_cached_data(const std::string& directory)
{
    int ret = 0;
    boost::filesystem::path directory_path(directory);

    if (!fs::exists(directory_path)) {
        BOOST_LOG_TRIVIAL(info) << boost::format("directory %1% not exist.")%directory;
        return CLI_IMPORT_CACHE_NOT_FOUND;
    }

    auto find_region = [this](PrintObject* object, size_t config_hash) -> const PrintRegion* {
        int regions_count = object->num_printing_regions();
        for (int index = 0; index < regions_count; index++ )
        {
            const PrintRegion&  print_region = object->printing_region(index);
            if (print_region.config_hash() == config_hash ) {
                return &print_region;
            }
        }
        return NULL;
    };

    int count = 0;
    std::vector<std::pair<std::string, PrintObject*>> object_filenames;
    for (PrintObject *obj : m_objects) {
        const ModelObject* model_obj = obj->model_object();
        const PrintInstance &print_instance = obj->instances()[0];
        const ModelInstance *model_instance = print_instance.model_instance;

        obj->clear_layers();
        obj->clear_support_layers();

        int identify_id = model_instance->loaded_id;
        if (identify_id <= 0) {
            //for old 3mf
            identify_id = model_instance->id().id;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": object %1%'s loaded_id is 0, need to use the instance_id %2%")%model_obj->name %identify_id;
            //continue;
        }
        std::string file_name = directory +"/obj_"+std::to_string(identify_id)+".json";

        if (!fs::exists(file_name)) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": file %1% not exist, maybe a shared object, skip it")%file_name;
            continue;
        }
        object_filenames.push_back({file_name, obj});
    }

    boost::mutex mutex;
    std::vector<json> object_jsons(object_filenames.size());
    tbb::parallel_for(
        tbb::blocked_range<size_t>(0, object_filenames.size()),
        [object_filenames, &ret, &object_jsons, &mutex](const tbb::blocked_range<size_t>& filename_range) {
            for (size_t filename_index = filename_range.begin(); filename_index < filename_range.end(); ++ filename_index) {
                try {
                    json root_json;
                    boost::nowide::ifstream ifs(object_filenames[filename_index].first);
                    ifs >> root_json;
                    object_jsons[filename_index] = std::move(root_json);
                }
                catch(std::exception &err) {
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load from "<<object_filenames[filename_index].first<<" got a generic exception, reason = " << err.what();
                    boost::unique_lock l(mutex);
                    ret = CLI_IMPORT_CACHE_LOAD_FAILED;
                }
            }
        }
    );

    if (ret) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< boost::format(": load json failed.");
        return ret;
    }

    for (int obj_index = 0; obj_index < object_jsons.size(); obj_index++) {
        json& root_json = object_jsons[obj_index];
        PrintObject *obj = object_filenames[obj_index].second;

        try {
            //boost::nowide::ifstream ifs(file_name);
            //ifs >> root_json;

            std::string name = root_json.at(JSON_OBJECT_NAME);
            int identify_id = root_json.at(JSON_IDENTIFY_ID);
            int layer_count = 0, support_layer_count = 0, firstlayer_group_count = 0;

            layer_count = root_json[JSON_LAYERS].size();
            support_layer_count = root_json[JSON_SUPPORT_LAYERS].size();
            firstlayer_group_count = root_json[JSON_FIRSTLAYER_GROUPS].size();

            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(":will load %1%, identify_id %2%, layer_count %3%, support_layer_count %4%, firstlayer_group_count %5%")
                %name %identify_id %layer_count %support_layer_count %firstlayer_group_count;

            Layer* previous_layer = NULL;
            //create layer and layer regions
            for (int index = 0; index < layer_count; index++)
            {
                json& layer_json = root_json[JSON_LAYERS][index];
                Layer* new_layer = obj->add_layer(layer_json[JSON_LAYER_ID], layer_json[JSON_LAYER_HEIGHT], layer_json[JSON_LAYER_PRINT_Z], layer_json[JSON_LAYER_SLICE_Z]);
                if (!new_layer) {
                    BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":create_layer failed, out of memory");
                    return CLI_OUT_OF_MEMORY;
                }
                if (previous_layer) {
                    previous_layer->upper_layer = new_layer;
                    new_layer->lower_layer = previous_layer;
                }
                previous_layer = new_layer;

                //layer regions
                int layer_regions_count = layer_json[JSON_LAYER_REGIONS].size();
                for (int region_index = 0; region_index < layer_regions_count; region_index++)
                {
                    json& region_json = layer_json[JSON_LAYER_REGIONS][region_index];
                    size_t config_hash = region_json[JSON_LAYER_REGION_CONFIG_HASH];
                    const PrintRegion *print_region = find_region(obj, config_hash);

                    if (!print_region){
                        BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":can not find print region of object %1%, layer %2%, print_z %3%, layer_region %4%")
                            %name % index %new_layer->print_z %region_index;
                        //delete new_layer;
                        return CLI_IMPORT_CACHE_DATA_CAN_NOT_USE;
                    }

                    new_layer->add_region(print_region);
                }

            }

            //load the layer data parallel
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<<boost::format(": load the layers in parallel");
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->layer_count()),
                [&root_json, &obj](const tbb::blocked_range<size_t>& layer_range) {
                    for (size_t layer_index = layer_range.begin(); layer_index < layer_range.end(); ++ layer_index) {
                        const json& layer_json = root_json[JSON_LAYERS][layer_index];
                        Layer* layer = obj->get_layer(layer_index);
                        extract_layer(layer_json, *layer);
                    }
                }
            );

            //support layers
            Layer* previous_support_layer = NULL;
            //create support_layers
            for (int index = 0; index < support_layer_count; index++)
            {
                json& layer_json = root_json[JSON_SUPPORT_LAYERS][index];
                SupportLayer* new_support_layer = obj->add_support_layer(layer_json[JSON_LAYER_ID], layer_json[JSON_SUPPORT_LAYER_INTERFACE_ID], layer_json[JSON_LAYER_HEIGHT], layer_json[JSON_LAYER_PRINT_Z]);
                if (!new_support_layer) {
                    BOOST_LOG_TRIVIAL(error) <<__FUNCTION__<< boost::format(":add_support_layer failed, out of memory");
                    return CLI_OUT_OF_MEMORY;
                }
                if (previous_support_layer) {
                    previous_support_layer->upper_layer = new_support_layer;
                    new_support_layer->lower_layer = previous_support_layer;
                }
                previous_support_layer = new_support_layer;
            }

            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": finished load layers, start to load support_layers.");
            tbb::parallel_for(
                tbb::blocked_range<size_t>(0, obj->support_layer_count()),
                [&root_json, &obj](const tbb::blocked_range<size_t>& support_layer_range) {
                    for (size_t layer_index = support_layer_range.begin(); layer_index < support_layer_range.end(); ++ layer_index) {
                        const json& layer_json = root_json[JSON_SUPPORT_LAYERS][layer_index];
                        SupportLayer* support_layer = obj->get_support_layer(layer_index);
                        extract_support_layer(layer_json, *support_layer);
                    }
                }
            );

            //load first group volumes
            std::vector<groupedVolumeSlices>& firstlayer_objgroups = obj->firstLayerObjGroupsMod();
            for (int index = 0; index < firstlayer_group_count; index++)
            {
                json& firstlayer_group_json = root_json[JSON_FIRSTLAYER_GROUPS][index];
                groupedVolumeSlices firstlayer_group = firstlayer_group_json;
                //convert the id
                for (ObjectID& obj_id : firstlayer_group.volume_ids)
                {
                    ModelVolume* currentModelVolumePtr = nullptr;
                    ModelVolumePtrs& volumes_ptr = obj->model_object()->volumes;
                    size_t volume_count = volumes_ptr.size();
                    if (obj_id.id < volume_count) {
                        currentModelVolumePtr = volumes_ptr[obj_id.id];
                        obj_id = currentModelVolumePtr->id();
                    }
                    else {
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< boost::format(": can not find volume_id %1% from object file %2% in firstlayer groups, volume_count %3%!")
                            %obj_id.id %object_filenames[obj_index].first %volume_count;
                        return CLI_IMPORT_CACHE_LOAD_FAILED;
                    }
                }
                firstlayer_objgroups.push_back(std::move(firstlayer_group));
            }

            count ++;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": load object %1% from %2% successfully.")%count%object_filenames[obj_index].first;
        }
        catch(nlohmann::detail::parse_error &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<<object_filenames[obj_index].first<<" got a nlohmann::detail::parse_error, reason = " << err.what();
            return CLI_IMPORT_CACHE_LOAD_FAILED;
        }
        catch(std::exception &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load from "<<object_filenames[obj_index].first<<" got a generic exception, reason = " << err.what();
            ret = CLI_IMPORT_CACHE_LOAD_FAILED;
        }
    }

    object_jsons.clear();
    object_filenames.clear();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< boost::format(": total printobject count %1%, loaded %2%, ret=%3%")%m_objects.size() %count %ret;
    return ret;
}

BoundingBoxf3 PrintInstance::get_bounding_box() {
    return print_object->model_object()->instance_bounding_box(*model_instance, false);
}

Polygon PrintInstance::get_convex_hull_2d() {
    Polygon poly = print_object->model_object()->convex_hull_2d(model_instance->get_matrix());
    // Douglas-Peucker with the user's exclude_object_tolerance (Orca #16503; 0.5 mm by default, the former
    // fixed value) to reduce the number of points.
    poly.douglas_peucker(scale_(print_object->print()->config().exclude_object_tolerance.value));
    // Round coordinates to 0.1mm grid to limit decimal places
    poly.round_to_grid(scale_(0.1));
    return poly;
}

//BBS: instance_shift is too large because of multi-plate, apply without plate offset.
Point PrintInstance::shift_without_plate_offset() const
{
    const Print* print = print_object->print();
    const Vec3d plate_offset = print->get_plate_origin();
    return shift - Point(scaled(plate_offset.x()), scaled(plate_offset.y()));
}

PrintRegion *PrintObjectRegions::FuzzySkinPaintedRegion::parent_print_object_region(const LayerRangeRegions &layer_range) const
{
    using FuzzySkinParentType = PrintObjectRegions::FuzzySkinPaintedRegion::ParentType;

    if (this->parent_type == FuzzySkinParentType::PaintedRegion) {
        return layer_range.painted_regions[this->parent].region;
    }

    assert(this->parent_type == FuzzySkinParentType::VolumeRegion);
    return layer_range.volume_regions[this->parent].region;
}

int PrintObjectRegions::FuzzySkinPaintedRegion::parent_print_object_region_id(const LayerRangeRegions &layer_range) const
{
    return this->parent_print_object_region(layer_range)->print_object_region_id();
}

// Lines through the inside of a layer's wall, so that a part standing wholly inside the tower crosses something. The wall is
// the smallest outline of the layer; brim loops go around it.
static Polylines tower_inside_lines(const Polylines &outlines)
{
    constexpr double SPACING = 2.; // mm
    Polygon wall;
    double  wall_area = std::numeric_limits<double>::max();
    for (const Polyline &outline : outlines) {
        Polygon      polygon(outline.points);
        const double area = std::abs(polygon.area());
        if (area > 0. && area < wall_area) {
            wall      = std::move(polygon);
            wall_area = area;
        }
    }
    if (wall.empty())
        return {};
    wall.make_counter_clockwise();
    const BoundingBox bbox = get_extents(wall);
    Polylines         lines;
    for (coord_t y = bbox.min.y() + coord_t(scale_(SPACING)); y < bbox.max.y(); y += coord_t(scale_(SPACING)))
        lines.emplace_back(Points{ Point(bbox.min.x(), y), Point(bbox.max.x(), y) });
    return intersection_pl(lines, wall);
}

ExtrusionLayers FakeWipeTower::getTrueExtrusionLayersFromWipeTower() const 
{ 
    ExtrusionLayers wtels;
    wtels.type = ExtrusionLayersType::WIPE_TOWER;
    const std::map<float, Polylines> &outer_wall = conflict_wall.empty() ? this->outer_wall : conflict_wall;

    std::vector<float> layer_heights;
    layer_heights.reserve(outer_wall.size());
    auto pre = outer_wall.begin();
    for (auto it = outer_wall.begin(); it != outer_wall.end(); ++it) {
        if (it == outer_wall.begin())
            layer_heights.push_back(it->first);
        else {
            layer_heights.push_back(it->first - pre->first);
            ++pre;
        }
    }
    Point trans = {scale_(pos.x()), scale_(pos.y())};
    const double rotation = Geometry::deg2rad(double(rotation_angle));
    for (auto it = outer_wall.begin(); it != outer_wall.end(); ++it) {
        int index = std::distance(outer_wall.begin(), it);
        ExtrusionLayer el;
        ExtrusionPaths paths;
        Polylines polylines = it->second;
        append(polylines, tower_inside_lines(it->second));
        paths.reserve(polylines.size());
        for (auto& polyline : polylines) {
            ExtrusionPath path(ExtrusionRole::erWipeTower, 0.0, 0.0, layer_heights[index]);
            // As the G-code: turned about the tower's corner, then moved.
            if (rotation != 0.)
                polyline.rotate(rotation);
            polyline.translate(trans);
            path.polyline = std::move(polyline);
            paths.push_back(path);
        }
        el.paths = std::move(paths);
        el.bottom_z = it->first - layer_heights[index];
        el.layer = nullptr;
        wtels.push_back(el);
    }
    return wtels;
}

} // namespace Slic3r
