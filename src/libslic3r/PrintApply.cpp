#include "BambuFlowSupport.hpp"
#include "CurvedTops.hpp"
#include "FilamentGroupUtils.hpp"
#include "FilamentMapDecision.hpp"
#include "FilamentMapDecisionCache.hpp"
#include "GCode/ToolOrdering.hpp"
#include "LightWallProtection.hpp"
#include "MixedFilament.hpp"
#include "Model.hpp"
#include "Print.hpp"
#include "ToolSlots.hpp"
#include "NozzleProcess.hpp"
#include "NozzleOverride.hpp"
#include "GCode/WipeTowerEstimate.hpp"

#include <boost/log/trivial.hpp>
#include <algorithm>
#include <cfloat>
#include <initializer_list>
#include <iterator>
#include <memory>

namespace Slic3r {

// Add or remove support and Precise Seam modifier ModelVolumes from model_object_dst to match the ModelVolumes of model_object_new
// in the exact order and with the same IDs.
// Other volume types must already match model_object_new in the correct order.
// Friend to ModelVolume to allow copying.
// static is not accepted by gcc if declared as a friend of ModelObject.
/* static */ void model_volume_list_update_supports_and_seams(ModelObject &model_object_dst, const ModelObject &model_object_new)
{
    typedef std::pair<const ModelVolume*, bool> ModelVolumeWithStatus;
    std::vector<ModelVolumeWithStatus> old_volumes;
    old_volumes.reserve(model_object_dst.volumes.size());
    for (const ModelVolume *model_volume : model_object_dst.volumes)
        old_volumes.emplace_back(ModelVolumeWithStatus(model_volume, false));
    auto model_volume_lower = [](const ModelVolumeWithStatus &mv1, const ModelVolumeWithStatus &mv2){ return mv1.first->id() <  mv2.first->id(); };
    auto model_volume_equal = [](const ModelVolumeWithStatus &mv1, const ModelVolumeWithStatus &mv2){ return mv1.first->id() == mv2.first->id(); };
    std::sort(old_volumes.begin(), old_volumes.end(), model_volume_lower);
    model_object_dst.volumes.clear();
    model_object_dst.volumes.reserve(model_object_new.volumes.size());
    for (const ModelVolume *model_volume_src : model_object_new.volumes) {
        ModelVolumeWithStatus key(model_volume_src, false);
        auto it = std::lower_bound(old_volumes.begin(), old_volumes.end(), key, model_volume_lower);
        if (it != old_volumes.end() && model_volume_equal(*it, key)) {
            // The volume was found in the old list. Just copy it.
            assert(! it->second); // not consumed yet
            it->second = true;
            ModelVolume *model_volume_dst = const_cast<ModelVolume*>(it->first);
            // Type may switch within support family, within precise_seam family, or between them.
            assert((model_volume_dst->is_support_modifier() && model_volume_src->is_support_modifier()) ||
                   (model_volume_dst->is_precise_seam()     && model_volume_src->is_precise_seam())     ||
                   (model_volume_dst->is_support_modifier() && model_volume_src->is_precise_seam())     ||
                   (model_volume_dst->is_precise_seam()     && model_volume_src->is_support_modifier()) ||
                   model_volume_dst->type() == model_volume_src->type());
            model_object_dst.volumes.emplace_back(model_volume_dst);
            if (model_volume_dst->is_support_modifier() || model_volume_dst->is_precise_seam()) {
                // Type may have been switched within or between support/precise_seam families.
                model_volume_dst->set_type(model_volume_src->type());
                model_volume_dst->set_transformation(model_volume_src->get_transformation());
            }
            assert(model_volume_dst->get_matrix().isApprox(model_volume_src->get_matrix()));
        } else {
            // The volume was not found in the old list. Create a new copy.
            assert(model_volume_src->is_support_modifier() || model_volume_src->is_precise_seam());
            model_object_dst.volumes.emplace_back(new ModelVolume(*model_volume_src));
            model_object_dst.volumes.back()->set_model_object(&model_object_dst);
        }
    }
    // Release the non-consumed old volumes (those were deleted from the new list).
    for (ModelVolumeWithStatus &mv_with_status : old_volumes)
        if (! mv_with_status.second)
            delete mv_with_status.first;
}

// Copy configs of ModelVolumes matching type_filter predicate from src to dst.
// Mirrors the template pattern of model_volume_list_changed() in Model.cpp.
template<typename TypeFilterFn>
static inline void model_volume_list_copy_configs(ModelObject &model_object_dst, const ModelObject &model_object_src, TypeFilterFn type_filter)
{
    size_t i_src, i_dst;
    for (i_src = 0, i_dst = 0; i_src < model_object_src.volumes.size() && i_dst < model_object_dst.volumes.size();) {
        const ModelVolume &mv_src = *model_object_src.volumes[i_src];
        ModelVolume       &mv_dst = *model_object_dst.volumes[i_dst];
        if (! type_filter(mv_src.type())) {
            ++ i_src;
            continue;
        }
        if (! type_filter(mv_dst.type())) {
            ++ i_dst;
            continue;
        }
        assert(mv_src.id() == mv_dst.id());
        // Copy the ModelVolume data.
        mv_dst.name   = mv_src.name;
		mv_dst.config.assign_config(mv_src.config);
        assert(mv_dst.supported_facets.id() == mv_src.supported_facets.id());
        mv_dst.supported_facets.assign(mv_src.supported_facets);
        assert(mv_dst.seam_facets.id() == mv_src.seam_facets.id());
        mv_dst.seam_facets.assign(mv_src.seam_facets);
        assert(mv_dst.mmu_segmentation_facets.id() == mv_src.mmu_segmentation_facets.id());
        mv_dst.mmu_segmentation_facets.assign(mv_src.mmu_segmentation_facets);
        assert(mv_dst.fuzzy_skin_facets.id() == mv_src.fuzzy_skin_facets.id());
        mv_dst.fuzzy_skin_facets.assign(mv_src.fuzzy_skin_facets);
        assert(mv_dst.inset_facets.id() == mv_src.inset_facets.id());
        mv_dst.inset_facets.assign(mv_src.inset_facets);
        assert(mv_dst.open_top_facets.id() == mv_src.open_top_facets.id());
        mv_dst.open_top_facets.assign(mv_src.open_top_facets);
        //FIXME what to do with the materials?
        // mv_dst.m_material_id = mv_src.m_material_id;
        ++ i_src;
        ++ i_dst;
    }
}

// Convenience overload: single volume type.
static inline void model_volume_list_copy_configs(ModelObject &model_object_dst, const ModelObject &model_object_src, const ModelVolumeType type)
{
    model_volume_list_copy_configs(model_object_dst, model_object_src, [type](const ModelVolumeType t) { return t == type; });
}

// Convenience overload: multiple volume types at once (e.g. all precise seam types).
static inline void model_volume_list_copy_configs(ModelObject &model_object_dst, const ModelObject &model_object_src, const std::initializer_list<ModelVolumeType> &types)
{
    model_volume_list_copy_configs(model_object_dst, model_object_src, [&types](const ModelVolumeType t) {
        return std::find(types.begin(), types.end(), t) != types.end();
    });
}

static inline void layer_height_ranges_copy_configs(t_layer_config_ranges &lr_dst, const t_layer_config_ranges &lr_src)
{
    assert(lr_dst.size() == lr_src.size());
    auto it_src = lr_src.cbegin();
    for (auto &kvp_dst : lr_dst) {
        const auto &kvp_src = *it_src ++;
        assert(std::abs(kvp_dst.first.first  - kvp_src.first.first ) <= EPSILON);
        assert(std::abs(kvp_dst.first.second - kvp_src.first.second) <= EPSILON);
        // Layer heights are allowed do differ in case the layer height table is being overriden by the smooth profile.
        // assert(std::abs(kvp_dst.second.option("layer_height")->getFloat() - kvp_src.second.option("layer_height")->getFloat()) <= EPSILON);
        kvp_dst.second = kvp_src.second;
    }
}

static inline bool transform3d_lower(const Transform3d &lhs, const Transform3d &rhs)
{
    typedef Transform3d::Scalar T;
    const T *lv = lhs.data();
    const T *rv = rhs.data();
    for (size_t i = 0; i < 16; ++ i, ++ lv, ++ rv) {
        if (*lv < *rv)
            return true;
        else if (*lv > *rv)
            return false;
    }
    return false;
}

static inline bool transform3d_equal(const Transform3d &lhs, const Transform3d &rhs)
{
    typedef Transform3d::Scalar T;
    const T *lv = lhs.data();
    const T *rv = rhs.data();
    for (size_t i = 0; i < 16; ++ i, ++ lv, ++ rv)
        if (*lv != *rv)
            return false;
    return true;
}

struct PrintObjectTrafoAndInstances
{
    Transform3d    	trafo;
    PrintInstances	instances;
    bool operator<(const PrintObjectTrafoAndInstances &rhs) const { return transform3d_lower(this->trafo, rhs.trafo); }
};

// Generate a list of trafos and XY offsets for instances of a ModelObject
// Orca: Updated to include XYZ filament shrinkage compensation
static std::vector<PrintObjectTrafoAndInstances> print_objects_from_model_object(const ModelObject &model_object, const Vec3d &shrinkage_compensation)
{
    std::set<PrintObjectTrafoAndInstances> trafos;
    PrintObjectTrafoAndInstances           trafo;
    //BBS: add useful logs for debug
    int index = 0;
    for (ModelInstance *model_instance : model_object.instances) {
        if (model_instance->is_printable()) {
            // Orca: Updated with XYZ filament shrinkage compensation
            Geometry::Transformation model_instance_transformation = model_instance->get_transformation();
            trafo.trafo = model_instance_transformation.get_matrix_with_applied_shrinkage_compensation(shrinkage_compensation);
            
            auto shift = Point::new_scale(trafo.trafo.data()[12], trafo.trafo.data()[13]);
            // Reset the XY axes of the transformation.
            trafo.trafo.data()[12] = 0;
            trafo.trafo.data()[13] = 0;
            // Edge: the compensation scales about the instance's origin, which moves a part whose mesh isn't centred on
            // it. Scale about the part's centre in XY instead; Z keeps scaling from the bed.
            const Vec2d grow = Vec2d::Ones() - shrinkage_compensation.head<2>();
            if (! grow.isZero(EPSILON)) {
                const Vec2d center = (model_instance_transformation.get_matrix_no_offset() * model_object.raw_mesh_bounding_box().center()).head<2>();
                if (! center.isZero(EPSILON)) {
                    trafo.trafo.data()[12] = grow.x() * center.x();
                    trafo.trafo.data()[13] = grow.y() * center.y();
                }
            }
            // Search or insert a trafo.
            auto it = trafos.emplace(trafo).first;
            const_cast<PrintObjectTrafoAndInstances&>(*it).instances.emplace_back(PrintInstance{ nullptr, model_instance, shift });
            //BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", Line %1%: found object %2%'s instance %3% for print")%__LINE__ %model_object.name %index;
        }
        else {
            //BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", Line %1%: found object %2%'s instance %3% not printable")%__LINE__ %model_object.name %index;
            //BOOST_LOG_TRIVIAL(debug) << boost::format(" object printable %1%, instance printable %2%, print_volume_state %3%")%model_object.printable %model_instance->printable %model_instance->print_volume_state;
        }
        index++;
    }

    //BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", Line %1%: got %2% print objects")%__LINE__ %trafos.size();
    return std::vector<PrintObjectTrafoAndInstances>(trafos.begin(), trafos.end());
}

// Compare just the layer ranges and their layer heights, not the associated configs.
// Ignore the layer heights if check_layer_heights is false.
static bool layer_height_ranges_equal(const t_layer_config_ranges &lr1, const t_layer_config_ranges &lr2, bool check_layer_height)
{
    if (lr1.size() != lr2.size())
        return false;
    auto it2 = lr2.begin();
    for (const auto &kvp1 : lr1) {
        const auto &kvp2 = *it2 ++;
        // A range without a layer height prints at the object's (layer_height_profile_from_ranges()): two such ranges are equal.
        const ConfigOption *lh1 = kvp1.second.option("layer_height");
        const ConfigOption *lh2 = kvp2.second.option("layer_height");
        if ((lh1 == nullptr) != (lh2 == nullptr))
            return false;
        if (std::abs(kvp1.first.first  - kvp2.first.first ) > EPSILON ||
            std::abs(kvp1.first.second - kvp2.first.second) > EPSILON ||
            (check_layer_height && lh1 != nullptr && std::abs(lh1->getFloat() - lh2->getFloat()) > EPSILON))
            return false;
    }
    return true;
}

// Returns true if va == vb when all CustomGCode items that are not ToolChangeCode are ignored.
static bool custom_per_printz_gcodes_tool_changes_differ(const std::vector<CustomGCode::Item> &va, const std::vector<CustomGCode::Item> &vb)
{
	auto it_a = va.begin();
	auto it_b = vb.begin();
	while (it_a != va.end() || it_b != vb.end()) {
		if (it_a != va.end() && it_a->type != CustomGCode::ToolChange) {
			// Skip any CustomGCode items, which are not tool changes.
			++ it_a;
			continue;
		}
		if (it_b != vb.end() && it_b->type != CustomGCode::ToolChange) {
			// Skip any CustomGCode items, which are not tool changes.
			++ it_b;
			continue;
		}
		if (it_a == va.end() || it_b == vb.end())
			// va or vb contains more Tool Changes than the other.
			return true;
		assert(it_a->type == CustomGCode::ToolChange);
		assert(it_b->type == CustomGCode::ToolChange);
		if (*it_a != *it_b)
			// The two Tool Changes differ.
			return true;
		++ it_a;
		++ it_b;
	}
	// There is no change in custom Tool Changes.
	return false;
}

// Collect changes to print config, account for overrides of extruder retract values by filament presets.
//BBS: add plate index
static inline bool config_options_equal(const ConfigOption *lhs, const ConfigOption *rhs)
{
    if (lhs == nullptr || rhs == nullptr)
        return false;
    if (lhs->type() != rhs->type())
        return false;
    return *lhs == *rhs;
}

// Filament flow-variant keys are packed by filament_flow_step_size. Printer retract
// vectors are 1:1 with filament / tool id. Copying the packed override (apply_override
// by raw index) makes T1 read F0's High-Flow slot. Unpack to per-filament values first.
static ConfigOption *unpack_filament_flow_override(const ConfigOption *filament_opt, const ConfigBase &config)
{
    auto *unpacked = filament_opt->clone();
    auto *vec      = dynamic_cast<ConfigOptionVectorBase *>(unpacked);
    if (vec == nullptr)
        return unpacked;
    // set_at throws ConfigurationError on an empty source vector. Fall back to the clone.
    const auto *src = dynamic_cast<const ConfigOptionVectorBase *>(filament_opt);
    if (src == nullptr || src->empty())
        return unpacked;
    const size_t n = flow_variant_filament_count(config);
    vec->resize(n);
    for (size_t i = 0; i < n; ++i) {
        const size_t packed = get_config_idx(config, ConfigFlowDomain::Filament, static_cast<unsigned int>(i));
        vec->set_at(filament_opt, i, packed);
    }
    return unpacked;
}

// A filament's retraction override over the printer's value. ConfigOptionVector::apply_override writes values[0] into
// every nil entry, which is right while the printer's vector holds one value for every filament. On a mixed-drive
// grouping machine (X2D) it holds each filament's own extruder value, so a nil filament keeps its own entry: the right
// extruder's Bowden 2 mm, not filament 1's Direct Drive 0.8 mm (flow variants PR 1, owner hand test 2026-11-27).
static void apply_filament_retract_override(ConfigOption *machine, const ConfigOption *filament, bool keep_machine_for_nil)
{
    auto       *values    = dynamic_cast<ConfigOptionVectorBase *>(machine);
    const auto *overrides = dynamic_cast<const ConfigOptionVectorBase *>(filament);
    if (!keep_machine_for_nil || values == nullptr || overrides == nullptr || !filament->nullable() || machine->nullable() ||
        machine->type() != filament->type()) {
        machine->apply_override(filament);
        return;
    }
    // Both hold one value per filament here; a longer override's extra entries have no filament to go to.
    for (size_t i = 0; i < overrides->size() && i < values->size(); ++i)
        if (!overrides->is_nil(i))
            values->set_at(filament, i, i);
}

// Flow variants PR 1: the keys resolve_printer_extruder_variants reads on a mixed-drive grouping machine (X2D).
static const std::vector<std::string> &printer_variant_layout_keys()
{
    static const std::vector<std::string> keys = [] {
        std::vector<std::string> out { "printer_extruder_id", "printer_extruder_variant", "extruder_variant_list", "extruder_type",
                                       "nozzle_volume_type", "nozzle_diameter", "single_extruder_multi_material", "filament_diameter",
                                       "filament_map", "filament_nozzle_assignment" };
        for (const std::string &key : print_config_def.extruder_option_keys())
            if (is_printer_extruder_variant_option(key))
                out.push_back(key);
        return out;
    }();
    return keys;
}

// Those keys of an unresolved config on a mixed-drive grouping machine, else null.
static std::shared_ptr<const DynamicPrintConfig> make_printer_variant_layout(const DynamicPrintConfig &config)
{
    if (printer_extruder_variant_filament_sources(config).empty())
        return nullptr;
    auto layout = std::make_shared<DynamicPrintConfig>();
    layout->apply_only(config, printer_variant_layout_keys(), true);
    return layout;
}

// The per-variant printer values of `layout` resolved for `filament_map` (one per filament), written into `out`.
static void apply_printer_variant_layout(DynamicPrintConfig &out, const DynamicPrintConfig &layout, const std::vector<int> &filament_map)
{
    DynamicPrintConfig resolved = layout;
    resolved.option<ConfigOptionInts>("filament_map", true)->values = filament_map;
    resolve_printer_extruder_variants(resolved);
    for (const std::string &key : print_config_def.extruder_option_keys())
        if (is_printer_extruder_variant_option(key))
            if (const ConfigOption *opt = resolved.option(key))
                out.set_key_value(key, opt->clone());
}

bool Print::realign_printer_variants_to_filament_map(const std::vector<int> &filament_map)
{
    std::shared_ptr<const DynamicPrintConfig> layout;
    {
        std::scoped_lock<std::mutex> lock(m_printer_variant_layout_mutex);
        layout = m_printer_variant_layout;
    }
    if (!layout)
        return false;
    DynamicPrintConfig machine;
    apply_printer_variant_layout(machine, *layout, filament_map);

    // The same overrides print_config_diffs applies: a filament's own non-nil value wins, the cut retraction only
    // when the filament decides it.
    const std::vector<std::string> &retract_keys = print_config_def.extruder_retract_keys();
    const bool filament_decides_cut = m_config.enable_long_retraction_when_cut.value == LongRectrationLevel::EnableFilament;
    DynamicPrintConfig changed;
    for (const std::string &key : machine.keys()) {
        const ConfigOption *value = machine.option(key);
        // The machine value is what the config block shows (print_config_diffs leaves the full config without overrides).
        if (ConfigOption *full = m_full_print_config.option(key); full != nullptr && !(*full == *value))
            full->set(value);
        std::unique_ptr<ConfigOption> printed(value->clone());
        const bool cut_key = key == "long_retractions_when_cut" || key == "retraction_distances_when_cut";
        if (std::find(retract_keys.begin(), retract_keys.end(), key) != retract_keys.end() && (!cut_key || filament_decides_cut)) {
            const std::string filament_key = "filament_" + key;
            // The filament_ overrides are not PrintConfig members: read them from the full config, as apply() does.
            if (const ConfigOption *filament = m_full_print_config.option(filament_key)) {
                std::unique_ptr<ConfigOption> unpacked;
                if (is_filament_flow_variant_option(filament_key)) {
                    unpacked.reset(unpack_filament_flow_override(filament, m_full_print_config));
                    filament = unpacked.get();
                }
                if (!filament->is_nil())
                    apply_filament_retract_override(printed.get(), filament, true);
            }
        }
        ConfigOption *current = m_config.option(key);
        if (current != nullptr && !(*current == *printed)) {
            current->set(printed.get());
            changed.set_key_value(key, printed.release());
        }
    }
    if (changed.empty())
        return false;
    m_placeholder_parser.apply_config(changed);
    return true;
}

bool Print::follow_nozzle_flow_types(const MultiNozzleUtils::LayeredNozzleGroupResult &grouping)
{
    const std::vector<int> before = m_config.filament_volume_type.values;
    // One extruder: the types of the settings are the start, not the ones an earlier slice worked out.
    if (m_config.nozzle_diameter.size() == 1 && !m_filament_volume_type_input.empty())
        m_config.filament_volume_type.values = m_filament_volume_type_input;
    BambuFlowSupport::apply_filament_volume_types_from_map(m_config, &grouping);
    if (m_config.filament_volume_type.values == before)
        return false;
    m_full_print_config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = m_config.filament_volume_type.values;
    follow_filament_flow_in_process_slots(m_config);
    follow_filament_flow_in_process_slots(m_full_print_config);

    // The retraction overrides, as print_config_diffs() resolves them: the full config keeps the printer's own values.
    bool per_filament_printer_values;
    {
        std::scoped_lock<std::mutex> lock(m_printer_variant_layout_mutex);
        per_filament_printer_values = m_printer_variant_layout != nullptr;
    }
    const bool         filament_decides_cut = m_config.enable_long_retraction_when_cut.value == LongRectrationLevel::EnableFilament;
    DynamicPrintConfig changed;
    changed.set_key_value("filament_volume_type", m_config.filament_volume_type.clone());
    for (const std::string &key : print_config_def.extruder_retract_keys()) {
        const std::string   filament_key = "filament_" + key;
        const ConfigOption *machine      = m_full_print_config.option(key);
        const ConfigOption *filament     = m_full_print_config.option(filament_key);
        ConfigOption       *current      = m_config.option(key);
        const bool          cut_key      = key == "long_retractions_when_cut" || key == "retraction_distances_when_cut";
        if (!is_filament_flow_variant_option(filament_key) || machine == nullptr || filament == nullptr || current == nullptr ||
            (cut_key && !filament_decides_cut))
            continue;
        std::unique_ptr<ConfigOption> printed(machine->clone());
        std::unique_ptr<ConfigOption> unpacked(unpack_filament_flow_override(filament, m_full_print_config));
        if (!unpacked->is_nil())
            apply_filament_retract_override(printed.get(), unpacked.get(), per_filament_printer_values);
        if (*current == *printed)
            continue;
        current->set(printed.get());
        changed.set_key_value(key, printed.release());
    }
    m_placeholder_parser.apply_config(changed);
    return true;
}

static t_config_option_keys print_config_diffs(
    const PrintConfig        &current_config,
    const DynamicPrintConfig &new_full_config,
    DynamicPrintConfig       &filament_overrides,
    int plate_index,
    // Flow variants PR 1: the printer's retraction vectors hold one value per filament (X2D), see
    // apply_filament_retract_override.
    bool per_filament_printer_values = false)
{
    const std::vector<std::string> &extruder_retract_keys = print_config_def.extruder_retract_keys();
    const std::string               filament_prefix       = "filament_";
    t_config_option_keys            print_diff;
    for (const t_config_option_key &opt_key : current_config.keys()) {
        //if (opt_key == "wipe_tower_filament")
        //    continue;
        const ConfigOption *opt_old = current_config.option(opt_key);
        assert(opt_old != nullptr);
        const ConfigOption *opt_new = new_full_config.option(opt_key);
        // assert(opt_new != nullptr);
        if (opt_new == nullptr)
            //FIXME This may happen when executing some test cases.
            continue;

        auto                iter             = std::find(extruder_retract_keys.begin(), extruder_retract_keys.end(), opt_key);

        // const ConfigOption *opt_new_filament = std::binary_search(extruder_retract_keys.begin(), extruder_retract_keys.end(), opt_key) ? new_full_config.option(filament_prefix + opt_key) : nullptr;
        const ConfigOption* opt_new_filament = (iter == extruder_retract_keys.end()) ? nullptr :
                                                                                       new_full_config.option(filament_prefix + opt_key);
        std::unique_ptr<ConfigOption> unpacked_filament;
        if (opt_new_filament != nullptr && is_filament_flow_variant_option(filament_prefix + opt_key)) {
            unpacked_filament.reset(unpack_filament_flow_override(opt_new_filament, new_full_config));
            opt_new_filament = unpacked_filament.get();
        }
        if (opt_new_filament != nullptr && ! opt_new_filament->is_nil()) {
            // An extruder retract override is available at some of the filament presets.
            bool overriden = opt_new->overriden_by(opt_new_filament);
            if (overriden || !config_options_equal(opt_old, opt_new)) {
                auto opt_copy = opt_new->clone();
                if (!((opt_key == "long_retractions_when_cut" || opt_key == "retraction_distances_when_cut")
                    && new_full_config.option<ConfigOptionInt>("enable_long_retraction_when_cut")->value != LongRectrationLevel::EnableFilament)) // ugly code, remove it later if firmware supports
                    apply_filament_retract_override(opt_copy, opt_new_filament, per_filament_printer_values);
                bool changed = !config_options_equal(opt_old, opt_copy);
                if (changed)
                    print_diff.emplace_back(opt_key);
                if (changed || overriden) {
                    if ((opt_key == "long_retractions_when_cut" || opt_key == "retraction_distances_when_cut")
                        && new_full_config.option<ConfigOptionInt>("enable_long_retraction_when_cut")->value != LongRectrationLevel::EnableFilament)
                        continue;
                    // filament_overrides will be applied to the placeholder parser, which layers these parameters over full_print_config.
                    filament_overrides.set_key_value(opt_key, opt_copy);
                } else
                    delete opt_copy;
            }
        } else if (!config_options_equal(opt_new, opt_old)) {
            //BBS: add plate_index logic for wipe_tower_x/wipe_tower_y
            if (!opt_key.compare("wipe_tower_x") || !opt_key.compare("wipe_tower_y")) {
                const ConfigOptionFloats* option_new = dynamic_cast<const ConfigOptionFloats*>(opt_new);
                const ConfigOptionFloats* option_old = dynamic_cast<const ConfigOptionFloats*>(opt_old);
                if ((plate_index < option_new->values.size())&&(plate_index < option_old->values.size()))
                {
                    float value_new = option_new->values[plate_index];
                    float value_old = option_old->values[plate_index];
                    if (value_old != value_new)
                        print_diff.emplace_back(opt_key);
                }
                else if ((plate_index < option_new->values.size())||(plate_index < option_old->values.size()))
                    print_diff.emplace_back(opt_key);
            }
            else
                print_diff.emplace_back(opt_key);
        }
    }

    return print_diff;
}

// Prepare for storing of the full print config into new_full_config to be exported into the G-code and to be used by the PlaceholderParser.
//BBS: add plate index
static t_config_option_keys full_print_config_diffs(const DynamicPrintConfig &current_full_config, const DynamicPrintConfig &new_full_config, int plate_index)
{
    t_config_option_keys full_config_diff;
    for (const t_config_option_key &opt_key : new_full_config.keys()) {
        //if (opt_key == "wipe_tower_filament")
        //    continue;
        const ConfigOption *opt_old = current_full_config.option(opt_key);
        const ConfigOption *opt_new = new_full_config.option(opt_key);
        if (opt_old == nullptr || !config_options_equal(opt_new, opt_old)) {
            //BBS: add plate_index logic for wipe_tower_x/wipe_tower_y
            if (opt_old && (!opt_key.compare("wipe_tower_x") || !opt_key.compare("wipe_tower_y"))) {
                const ConfigOptionFloats* option_new = dynamic_cast<const ConfigOptionFloats*>(opt_new);
                const ConfigOptionFloats* option_old = dynamic_cast<const ConfigOptionFloats*>(opt_old);
                if ((plate_index < option_new->values.size())&&(plate_index < option_old->values.size()))
                {
                    float value_new = option_new->values[plate_index];
                    float value_old = option_old->values[plate_index];
                    if (value_old != value_new)
                        full_config_diff.emplace_back(opt_key);
                }
                else if ((plate_index < option_new->values.size())||(plate_index < option_old->values.size()))
                    full_config_diff.emplace_back(opt_key);
            }
            else
                full_config_diff.emplace_back(opt_key);
        }
    }
    return full_config_diff;
}

// Repository for solving partial overlaps of ModelObject::layer_config_ranges.
// Here the const DynamicPrintConfig* point to the config in ModelObject::layer_config_ranges.
class LayerRanges
{
public:
    struct LayerRange {
        t_layer_height_range        layer_height_range;
        // Config is owned by the associated ModelObject.
        const DynamicPrintConfig*   config { nullptr };

        bool operator<(const LayerRange &rhs) const throw() { return this->layer_height_range < rhs.layer_height_range; }
    };

    LayerRanges() = default;
    LayerRanges(const t_layer_config_ranges &in, double shrinkage_compensation_z) { this->assign(in, shrinkage_compensation_z); }

    // Convert input config ranges into continuous non-overlapping sorted vector of intervals and their configs.
    // Orca #16491: the input ranges are uncompensated print heights, the intervals are scaled by the Z shrinkage
    // compensation like the PrintObject trafo the regions are generated in.
    void assign(const t_layer_config_ranges &in, double shrinkage_compensation_z) {
        m_ranges.clear();
        m_ranges.reserve(in.size());
        // Input ranges are sorted lexicographically. First range trims the other ranges.
        coordf_t last_z = 0;
        for (const std::pair<const t_layer_height_range, ModelConfig> &range : in)
            if (range.first.second > last_z) {
                coordf_t min_z = std::max(range.first.first, 0.);
                if (min_z > last_z + EPSILON) {
                    m_ranges.push_back({ t_layer_height_range(last_z, min_z) });
                    last_z = min_z;
                }
                if (range.first.second > last_z + EPSILON) {
                    const DynamicPrintConfig *cfg = &range.second.get();
                    m_ranges.push_back({ t_layer_height_range(last_z, range.first.second), cfg });
                    last_z = range.first.second;
                }
            }
        if (m_ranges.empty())
            m_ranges.push_back({ t_layer_height_range(0, DBL_MAX) });
        else if (m_ranges.back().config == nullptr)
            m_ranges.back().layer_height_range.second = DBL_MAX;
        else
            m_ranges.push_back({ t_layer_height_range(m_ranges.back().layer_height_range.second, DBL_MAX) });
        for (LayerRange &range : m_ranges) {
            range.layer_height_range.first *= shrinkage_compensation_z;
            if (range.layer_height_range.second != DBL_MAX)
                range.layer_height_range.second *= shrinkage_compensation_z;
        }
    }

    const DynamicPrintConfig* config(const t_layer_height_range &range) const {
        auto it = std::lower_bound(m_ranges.begin(), m_ranges.end(), LayerRange{ { range.first - EPSILON, range.second - EPSILON } });
        // #ys_FIXME_COLOR
        // assert(it != m_ranges.end());
        // assert(it == m_ranges.end() || std::abs(it->first.first  - range.first ) < EPSILON);
        // assert(it == m_ranges.end() || std::abs(it->first.second - range.second) < EPSILON);
        if (it == m_ranges.end() ||
            std::abs(it->layer_height_range.first - range.first) > EPSILON ||
            std::abs(it->layer_height_range.second - range.second) > EPSILON )
            return nullptr; // desired range doesn't found
        return it == m_ranges.end() ? nullptr : it->config;
    }

    std::vector<LayerRange>::const_iterator begin() const { return m_ranges.cbegin(); }
    std::vector<LayerRange>::const_iterator end  () const { return m_ranges.cend(); }
    size_t                                  size () const { return m_ranges.size(); }

private:
    // Layer ranges with their config overrides and list of volumes with their snug bounding boxes in a given layer range.
    std::vector<LayerRange>  m_ranges;
};

// To track Model / ModelObject updates between the front end and back end, including layer height ranges, their configs,
// and snug bounding boxes of ModelVolumes.
struct ModelObjectStatus {
    enum Status {
        Unknown,
        Old,
        New,
        Moved,
        Deleted,
    };

    enum class PrintObjectRegionsStatus {
        Invalid,
        Valid,
        PartiallyValid,
    };

    ModelObjectStatus(ObjectID id, Status status = Unknown) : id(id), status(status) {}
    ~ModelObjectStatus() { if (print_object_regions) print_object_regions->ref_cnt_dec(); }

    // Key of the set.
    ObjectID                                    id;
    // Status of this ModelObject with id on apply().
    Status                                      status;
    // PrintObjects to be generated for this ModelObject including their base transformation.
    std::vector<PrintObjectTrafoAndInstances>   print_instances;
    // Regions shared by the associated PrintObjects.
    PrintObjectRegions                         *print_object_regions { nullptr };
    // Status of the above.
    PrintObjectRegionsStatus                    print_object_regions_status { PrintObjectRegionsStatus::Invalid };

    // Search by id.
    bool operator<(const ModelObjectStatus &rhs) const { return id < rhs.id; }
};

struct ModelObjectStatusDB
{
    void add(const ModelObject &model_object, const ModelObjectStatus::Status status) {
        assert(db.find(ModelObjectStatus(model_object.id())) == db.end());
        db.emplace(model_object.id(), status);
    }

    bool add_if_new(const ModelObject &model_object, const ModelObjectStatus::Status status) {
        auto it = db.find(ModelObjectStatus(model_object.id()));
        if (it == db.end()) {
            db.emplace_hint(it, model_object.id(), status);
            return true;
        }
        return false;
    }

    const ModelObjectStatus& get(const ModelObject &model_object) {
        auto it = db.find(ModelObjectStatus(model_object.id()));
        assert(it != db.end());
        return *it;
    }

    const ModelObjectStatus& reuse(const ModelObject &model_object) {
        const ModelObjectStatus &result = this->get(model_object);
        assert(result.status != ModelObjectStatus::Deleted);
        return result;
    }

    std::set<ModelObjectStatus> db;
};

struct PrintObjectStatus {
    enum Status {
        Unknown,
        Deleted,
        Reused,
        New
    };

    PrintObjectStatus(PrintObject *print_object, Status status = Unknown) :
        id(print_object->model_object()->id()),
        print_object(print_object),
        trafo(print_object->trafo()),
        status(status) {}
    PrintObjectStatus(ObjectID id) : id(id), print_object(nullptr), trafo(Transform3d::Identity()), status(Unknown) {}

    // ID of the ModelObject & PrintObject
    ObjectID         id;
    // Pointer to the old PrintObject
    PrintObject     *print_object;
    // Trafo generated with model_object->world_matrix(true)
    Transform3d      trafo;
    Status           status;

    // Search by id.
    bool operator<(const PrintObjectStatus &rhs) const { return id < rhs.id; }
};

class PrintObjectStatusDB {
public:
    using iterator          = std::multiset<PrintObjectStatus>::iterator;
    using const_iterator    = std::multiset<PrintObjectStatus>::const_iterator;

    PrintObjectStatusDB(const PrintObjectPtrs &print_objects) {
        for (PrintObject *print_object : print_objects)
            m_db.emplace(PrintObjectStatus(print_object));
    }

    struct iterator_range : std::pair<const_iterator, const_iterator>
    {
        using std::pair<const_iterator, const_iterator>::pair;
        iterator_range(const std::pair<const_iterator, const_iterator> in) : std::pair<const_iterator, const_iterator>(in) {}

        const_iterator begin() throw() { return this->first; }
        const_iterator end() throw() { return this->second; }
    };

    iterator_range get_range(const ModelObject &model_object) const {
        return m_db.equal_range(PrintObjectStatus(model_object.id()));
    }

    iterator_range get_range(const ModelObjectStatus &model_object_status) const {
        return m_db.equal_range(PrintObjectStatus(model_object_status.id));
    }

    size_t count(const ModelObject &model_object) {
        return m_db.count(PrintObjectStatus(model_object.id()));
    }

    std::multiset<PrintObjectStatus>::iterator begin() { return m_db.begin(); }
    std::multiset<PrintObjectStatus>::iterator end()   { return m_db.end(); }

    void clear() {
        m_db.clear();
    }

private:
    std::multiset<PrintObjectStatus> m_db;
};

static inline bool model_volume_solid_or_modifier(const ModelVolume &mv)
{
    ModelVolumeType type = mv.type();
    return type == ModelVolumeType::MODEL_PART || type == ModelVolumeType::NEGATIVE_VOLUME || type == ModelVolumeType::PARAMETER_MODIFIER;
}

static inline Transform3f trafo_for_bbox(const Transform3d &object_trafo, const Transform3d &volume_trafo)
{
    // Orca: Keep the volume's local XY offset; zero only object bed placement
    Transform3d object_trafo_local = object_trafo;
    object_trafo_local.translation().x() = 0.;
    object_trafo_local.translation().y() = 0.;
    Transform3d m = object_trafo_local * volume_trafo;
    return m.cast<float>();
}

static inline bool trafos_differ_in_rotation_by_z_and_mirroring_by_xy_only(const Transform3d &t1, const Transform3d &t2)
{
    if (std::abs(t1.translation().z() - t2.translation().z()) > EPSILON)
        // One of the object is higher than the other above the build plate (or below the build plate).
        return false;
    Matrix3d m1 = t1.matrix().block<3, 3>(0, 0);
    Matrix3d m2 = t2.matrix().block<3, 3>(0, 0);
    Matrix3d m = m2.inverse() * m1;
    Vec3d    z = m.block<3, 1>(0, 2);
    if (std::abs(z.x()) > EPSILON || std::abs(z.y()) > EPSILON || std::abs(z.z() - 1.) > EPSILON)
        // Z direction or length changed.
        return false;
    // Z still points in the same direction and it has the same length.
    Vec3d    x = m.block<3, 1>(0, 0);
    Vec3d    y = m.block<3, 1>(0, 1);
    if (std::abs(x.z()) > EPSILON || std::abs(y.z()) > EPSILON)
        return false;
    double   lx2 = x.squaredNorm();
    double   ly2 = y.squaredNorm();
    if (lx2 - 1. > EPSILON * EPSILON || ly2 - 1. > EPSILON * EPSILON)
        return false;
    // Verify whether the vectors x, y are still perpendicular.
    double   d   = x.dot(y);
    return std::abs(d * d) < EPSILON * lx2 * ly2;
}

// The trafos of the copies whose shape isn't the first one's up to a Z rotation: the regions all copies share have to cover them.
static std::vector<Transform3d> trafos_of_other_shape(const std::vector<PrintObjectTrafoAndInstances> &print_instances)
{
    std::vector<Transform3d> out;
    for (size_t i = 1; i < print_instances.size(); ++ i)
        if (const Transform3d &first = print_instances.front().trafo, &t = print_instances[i].trafo;
            std::abs(first.translation().z() - t.translation().z()) > EPSILON || ! Geometry::same_shape_up_to_z_rotation(first, t))
            out.emplace_back(t);
    return out;
}

static PrintObjectRegions::BoundingBox transformed_its_bbox2d(const indexed_triangle_set &its, const Transform3f &m, float offset)
{
    assert(! its.indices.empty());

    PrintObjectRegions::BoundingBox bbox(m * its.vertices[its.indices.front()(0)]);
    for (const stl_triangle_vertex_indices &tri : its.indices)
        for (int i = 0; i < 3; ++ i)
            bbox.extend(m * its.vertices[tri(i)]);
    bbox.min() -= Vec3f(offset, offset, float(EPSILON));
    bbox.max() += Vec3f(offset, offset, float(EPSILON));
    return bbox;
}

static void transformed_its_bboxes_in_z_ranges(
    const indexed_triangle_set                                    &its,
    const Transform3f                                             &m,
    const std::vector<t_layer_height_range>                       &z_ranges,
    std::vector<std::pair<PrintObjectRegions::BoundingBox, bool>> &bboxes,
    const float                                                    offset)
{
    bboxes.assign(z_ranges.size(), std::make_pair(PrintObjectRegions::BoundingBox(), false));
    for (const stl_triangle_vertex_indices &tri : its.indices) {
        const Vec3f pts[3] = { m * its.vertices[tri(0)], m * its.vertices[tri(1)], m * its.vertices[tri(2)] };
        for (size_t irange = 0; irange < z_ranges.size(); ++ irange) {
            const t_layer_height_range                       &z_range = z_ranges[irange];
            std::pair<PrintObjectRegions::BoundingBox, bool> &bbox    = bboxes[irange];
            auto bbox_extend = [&bbox](const Vec3f& p) {
                if (bbox.second) {
                    bbox.first.extend(p);
                } else {
                    bbox.first.min() = bbox.first.max() = p;
                    bbox.second = true;
                }
            };
            int iprev = 2;
            for (int iedge = 0; iedge < 3; ++ iedge) {
                const Vec3f *p1 = &pts[iprev];
                const Vec3f *p2 = &pts[iedge];
                // Sort the edge points by Z.
                if (p1->z() > p2->z())
                    std::swap(p1, p2);
                if (p2->z() <= z_range.first || p1->z() >= z_range.second) {
                    // Out of this slab.
                } else if (p1->z() < z_range.first) {
                    if (p2->z() > z_range.second) {
                        // Two intersections.
                        float zspan = p2->z() - p1->z();
                        float t1 = (z_range.first - p1->z())  / zspan;
                        float t2 = (z_range.second - p1->z()) / zspan;
                        Vec2f p = to_2d(*p1);
                        Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                        bbox_extend(to_3d((p + v * t1).eval(), float(z_range.first)));
                        bbox_extend(to_3d((p + v * t2).eval(), float(z_range.second)));
                    } else {
                        // Single intersection with the lower limit.
                        float t = (z_range.first - p1->z()) / (p2->z() - p1->z());
                        Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                        bbox_extend(to_3d((to_2d(*p1) + v * t).eval(), float(z_range.first)));
                        bbox_extend(*p2);
                    }
                } else if (p2->z() > z_range.second) {
                    // Single intersection with the upper limit.
                    float t = (z_range.second - p1->z()) / (p2->z() - p1->z());
                    Vec2f v(p2->x() - p1->x(), p2->y() - p1->y());
                    bbox_extend(to_3d((to_2d(*p1) + v * t).eval(), float(z_range.second)));
                    bbox_extend(*p1);
                } else {
                    // Both points are inside.
                    bbox_extend(*p1);
                    bbox_extend(*p2);
                }
                iprev = iedge;
            }
        }
    }

    for (std::pair<PrintObjectRegions::BoundingBox, bool> &bbox : bboxes) {
        bbox.first.min() -= Vec3f(offset, offset, float(EPSILON));
        bbox.first.max() += Vec3f(offset, offset, float(EPSILON));
    }
}

// Last PrintObject for this print_object_regions has been fully invalidated (deleted).
// Keep print_object_regions, but delete those volumes, which were either removed from new_volumes, or which rotated or scaled, so they need
// their bounding boxes to be recalculated.
void print_objects_regions_invalidate_keep_some_volumes(PrintObjectRegions &print_object_regions, ModelVolumePtrs old_volumes, ModelVolumePtrs new_volumes)
{
    print_object_regions.all_regions.clear();

    model_volumes_sort_by_id(old_volumes);
    model_volumes_sort_by_id(new_volumes);

    size_t i_cached_volume      = 0;
    size_t last_cached_volume   = 0;
    size_t i_old                = 0;
    for (size_t i_new = 0; i_new < new_volumes.size(); ++ i_new)
        if (model_volume_solid_or_modifier(*new_volumes[i_new])) {
            for (; i_old < old_volumes.size(); ++ i_old)
                if (old_volumes[i_old]->id() >= new_volumes[i_new]->id())
                    break;
            if (i_old != old_volumes.size() && old_volumes[i_old]->id() == new_volumes[i_new]->id()) {
                if (old_volumes[i_old]->get_matrix().isApprox(new_volumes[i_new]->get_matrix())) {
                    // Reuse the volume.
                    for (; print_object_regions.cached_volume_ids[i_cached_volume] < old_volumes[i_old]->id(); ++ i_cached_volume)
                        assert(i_cached_volume < print_object_regions.cached_volume_ids.size());
                    assert(i_cached_volume < print_object_regions.cached_volume_ids.size() && print_object_regions.cached_volume_ids[i_cached_volume] == old_volumes[i_old]->id());
                    print_object_regions.cached_volume_ids[last_cached_volume ++] = print_object_regions.cached_volume_ids[i_cached_volume ++];
                } else {
                    // Don't reuse the volume.
                }
            }
        }
    print_object_regions.cached_volume_ids.erase(print_object_regions.cached_volume_ids.begin() + last_cached_volume, print_object_regions.cached_volume_ids.end());
}

// Find a bounding box of a volume's part intersecting layer_range. Such a bounding box will likely be smaller in XY than the full bounding box,
// thus it will intersect with lower number of other volumes.
const PrintObjectRegions::BoundingBox* find_volume_extents(const PrintObjectRegions::LayerRangeRegions &layer_range, const ModelVolume &volume)
{
    auto it = lower_bound_by_predicate(layer_range.volumes.begin(), layer_range.volumes.end(), [&volume](const PrintObjectRegions::VolumeExtents &l){ return l.volume_id < volume.id(); });
    return it != layer_range.volumes.end() && it->volume_id == volume.id() ? &it->bbox : nullptr;
}

// Find a bounding box of a topmost printable volume referenced by this modifier given this_region_id.
PrintObjectRegions::BoundingBox find_modifier_volume_extents(const PrintObjectRegions::LayerRangeRegions &layer_range, const int this_region_id)
{
    // Find the top-most printable volume of this modifier, or the printable volume itself.
    const PrintObjectRegions::VolumeRegion &this_region = layer_range.volume_regions[this_region_id];
    const PrintObjectRegions::BoundingBox *this_extents = find_volume_extents(layer_range, *this_region.model_volume);
    assert(this_extents);
    PrintObjectRegions::BoundingBox out { *this_extents };
    if (! this_region.model_volume->is_model_part())
        for (int parent_region_id = this_region.parent;;) {
            assert(parent_region_id >= 0);
            const PrintObjectRegions::VolumeRegion &parent_region  = layer_range.volume_regions[parent_region_id];
            const PrintObjectRegions::BoundingBox  *parent_extents = find_volume_extents(layer_range, *parent_region.model_volume);
            assert(parent_extents);
            out.extend(*parent_extents);
            if (parent_region.model_volume->is_model_part())
                break;
            parent_region_id = parent_region.parent;
        }
    return out;
}

static const ModelVolume *root_model_part_for_parent_region(const PrintObjectRegions::LayerRangeRegions &layer_range, int parent_region_id)
{
    if (parent_region_id < 0 || parent_region_id >= int(layer_range.volume_regions.size()))
        return nullptr;

    const PrintObjectRegions::VolumeRegion *region = &layer_range.volume_regions[size_t(parent_region_id)];
    while (region != nullptr && !region->model_volume->is_model_part()) {
        if (region->parent < 0 || region->parent >= int(layer_range.volume_regions.size()))
            return nullptr;
        region = &layer_range.volume_regions[size_t(region->parent)];
    }

    return (region != nullptr && region->model_volume->is_model_part()) ? region->model_volume : nullptr;
}

static bool mm_paint_applies_to_parent_region(const PrintObjectRegions::LayerRangeRegions &layer_range, int parent_region_id)
{
    const ModelVolume *root_model_part = root_model_part_for_parent_region(layer_range, parent_region_id);
    return root_model_part != nullptr && root_model_part->is_mm_painted();
}

// Painted regions are built over a volume region unless it comes from an "Override paint" modifier: there
// the modifier's own filament wins, so apply_mm_segmentation() finds no painted target for its LayerRegion
// and keeps it whole. One predicate for generate_print_object_regions(), painted_region_targets_match()
// and verify_update_print_object_regions(), so the three can never disagree.
static bool paint_targets_parent_region(const PrintObjectRegions::LayerRangeRegions &layer_range, int parent_region_id)
{
    const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[size_t(parent_region_id)];
    return parent_region.region != nullptr &&
           (parent_region.model_volume->is_model_part() || parent_region.model_volume->is_modifier()) &&
           mm_paint_applies_to_parent_region(layer_range, parent_region_id) &&
           ! parent_region.region->config().override_paint.value;
}

// A modifier's region config over the volume region parent_region_id. "Override paint" only means
// something over colour painting: on an unpainted part it would make the modifier's region differ from its
// parent by this flag alone and split the walls at the modifier's boundary, so it is dropped there.
static PrintRegionConfig modifier_region_config(const PrintObjectRegions::LayerRangeRegions &layer_range, int parent_region_id,
                                                const ModelVolume &volume, size_t num_extruders)
{
    PrintRegionConfig config = region_config_from_model_volume(layer_range.volume_regions[size_t(parent_region_id)].region->config(),
                                                               nullptr, volume, num_extruders);
    if (config.override_paint.value && (num_extruders < 2 || ! mm_paint_applies_to_parent_region(layer_range, parent_region_id)))
        config.override_paint.value = false;
    return config;
}

void print_region_ref_inc(PrintRegion &r) { ++ r.m_ref_cnt; }
void print_region_ref_reset(PrintRegion &r) { r.m_ref_cnt = 0; }
int  print_region_ref_cnt(const PrintRegion &r) { return r.m_ref_cnt; }

// Image Row Phase 3 (fix/imagefill-dither-effect): does `filament_id` name an ENABLED
// ImageWeighted MixedFilament row that actually references an image? The Image Fill dialog
// (Plater::apply_image_fill) ALWAYS runs Phase 2's facet painting, tick or no tick, and then
// binds the part's own solid_infill_filament to the row's virtual id. Without this check the
// painted-region loop below would overwrite that virtual id with the painted PHYSICAL extruder
// id on every painted sub-region - and since the image fill paints essentially the whole top
// surface, that is nearly all of it - so Fill.cpp's image_row_configured_virtual_id() (which
// reads exactly this key) would see a physical id everywhere and never split anything. The row
// has to win on TOP SOLID INFILL of the painted faces; walls and sparse infill still follow the
// painted physical id exactly as before. See docs/superpowers/specs/
// 2026-09-07-imagemap-phase3-imagerow.md, "the dialog path".
static bool solid_infill_filament_is_image_row(const MixedFilamentManager &mixed_mgr, int filament_id, size_t num_physical)
{
    if (filament_id <= 0)
        return false;
    const unsigned int id = unsigned(filament_id);
    if (!mixed_mgr.is_mixed(id, num_physical))
        return false;
    const MixedFilament *mf = mixed_mgr.mixed_filament_from_id(id, num_physical);
    return mf != nullptr && mf->enabled && mf->distribution_mode == int(MixedFilament::ImageWeighted) &&
           ! mf->image_fill_ref.empty();
}

// EdgeSlicer surface filaments on a painted region: paint colours the visible skins and the outer wall too, as it
// colours the walls and the solid infill. With the surface keys and outer_wall_filament at 0 they already follow the
// painted wall_filament, and the config stays as it was (a painted region equal to its parent still aliases it).
// Owner 2026-12-23: paint wins over outer_wall_filament, wherever that was set. An Image Row on the outer wall is the
// one exception, as it is for wall_filament: the row is the same image as the paint, only finer.
static void paint_surface_filaments(PrintRegionConfig &cfg, int painted_extruder_id, const MixedFilamentManager &mixed_mgr,
                                    size_t num_physical)
{
    const bool follows_painted_wall = cfg.outer_wall_filament.value <= 0;
    if (cfg.top_surface_filament.value > 0 || ! follows_painted_wall)
        cfg.top_surface_filament.value = painted_extruder_id;
    if (cfg.bottom_surface_filament.value > 0 || ! follows_painted_wall)
        cfg.bottom_surface_filament.value = painted_extruder_id;
    if (! follows_painted_wall && ! solid_infill_filament_is_image_row(mixed_mgr, cfg.outer_wall_filament.value, num_physical))
        cfg.outer_wall_filament.value = 0; // follow the painted wall_filament
}

// Whether the sparse infill filament of a region was chosen explicitly rather than left at Default.
// The resolved region config cannot tell: it clamps Default to filament 1. This follows the override
// precedence of region_config_from_model_volume(): print default, object, part, material, layer range;
// Default (0) clears an earlier choice. A modifier inherits the choice of its parent region unless it
// sets its own.
// Edge's print-level PrintRegionConfig default is filament 1 (Orca's sparse_infill_filament_id uses
// 0 for Default), so a process value of 1 is not treated as an explicit pick.
// Edge's apply_to_print_region_config() also lets an object/part/modifier filament ("extruder" != 0)
// replace the sparse infill filament before that config's own feature keys are applied (Orca keeps an
// explicit feature filament over the base extruder instead). So an "extruder" clears an earlier
// explicit choice here too; otherwise a process choice would keep the object's filament, which is
// neither the choice nor the paint. Exception (keep_object_feature_filaments(), PrintObject.cpp): a
// part's "extruder" does not clear its object's own choice.
static bool has_explicit_sparse_infill_filament(const PrintObjectRegions::LayerRangeRegions &layer_range, int region_id,
                                               const PrintRegionConfig &default_region_config)
{
    static constexpr const char *key = "sparse_infill_filament";
    const auto sets_base_filament = [](const DynamicPrintConfig &config) {
        const auto *extruder = config.opt<ConfigOptionInt>("extruder");
        return extruder != nullptr && extruder->value != 0;
    };
    while (region_id >= 0) {
        const PrintObjectRegions::VolumeRegion &region = layer_range.volume_regions[region_id];
        const ModelVolume &volume = *region.model_volume;
        if (volume.is_model_part()) {
            bool explicit_choice = default_region_config.sparse_infill_filament.value > 1;
            const auto apply = [&explicit_choice, &sets_base_filament](const DynamicPrintConfig *config) {
                if (config == nullptr)
                    return;
                if (sets_base_filament(*config))
                    explicit_choice = false;
                if (const auto *choice = config->opt<ConfigOptionInt>(key))
                    explicit_choice = choice->value > 0;
            };
            apply(&volume.get_object()->config.get());
            const bool object_choice = explicit_choice;
            apply(&volume.config.get());
            if (! volume.material_id().empty())
                apply(&volume.material()->config.get());
            // keep_object_feature_filaments() (PrintObject.cpp): a part's own "extruder" no longer clears
            // the object's choice; only the part's own sparse_infill_filament (Default included) replaces it.
            if (object_choice && volume.get_object()->config.get().has(key)) {
                const DynamicPrintConfig *material = volume.material_id().empty() ? nullptr : &volume.material()->config.get();
                const bool part_filament = sets_base_filament(volume.config.get()) || (material != nullptr && sets_base_filament(*material));
                const bool part_key      = volume.config.get().has(key) || (material != nullptr && material->has(key));
                if (part_filament && ! part_key)
                    explicit_choice = true;
            }
            apply(layer_range.config);
            return explicit_choice;
        }
        if (const auto *choice = volume.config.get().opt<ConfigOptionInt>(key))
            return choice->value > 0;
        if (sets_base_filament(volume.config.get()))
            return false;
        region_id = region.parent;
    }
    return false;
}

// Verify whether the PrintRegions of a PrintObject are still valid, possibly after updating the region configs.
// Before region configs are updated, callback_invalidate() is called to possibly stop background processing.
// Returns false if this object needs to be resliced because regions were merged or split.
bool verify_update_print_object_regions(
    ModelVolumePtrs                     model_volumes,
    const PrintRegionConfig            &default_region_config,
    size_t                              num_extruders,
    PrintObjectRegions                 &print_object_regions,
    // Paint Depth Stage 2 (Task 3 item 2): see generate_print_object_regions()'s parameter of
    // the same name - must stay consistent with it so a toggle of paint_infill_override /
    // paint_depth_mode is picked up on the fast (region-reuse) path too, not just when
    // regions are regenerated from scratch.
    const bool                          paint_sparse_infill,
    // Image Row Phase 3: see generate_print_object_regions()'s parameters of the same names -
    // the painted-region loop below MUST mirror that function's own image-row exception, or the
    // fast (region-reuse) path would silently overwrite the row's virtual id back to the painted
    // physical id and the dither would stop firing after the first reslice.
    const MixedFilamentManager         &mixed_mgr,
    const size_t                        num_physical_filaments,
    const std::function<void(const PrintRegionConfig&, const PrintRegionConfig&, const t_config_option_keys&)> &callback_invalidate)
{
    // Sort by ModelVolume ID.
    model_volumes_sort_by_id(model_volumes);

    for (std::unique_ptr<PrintRegion> &region : print_object_regions.all_regions)
        print_region_ref_reset(*region);

    // Verify and / or update PrintRegions produced by ModelVolumes, layer range modifiers, modifier volumes.
    for (PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges) {
        // Each modifier ModelVolume intersecting this layer_range shall be referenced here at least once if it intersects some
        // printable ModelVolume at this layer_range even if it does not modify its overlapping printable ModelVolume configuration yet.
        // VolumeRegions reference ModelVolumes in layer_range.volume_regions the order they are stored in ModelObject volumes.
        // Remember whether a given modifier ModelVolume was visited already.
        auto it_model_volume_modifier_last = model_volumes.end();
        for (PrintObjectRegions::VolumeRegion &region : layer_range.volume_regions)
            if (region.model_volume->is_model_part() || region.model_volume->is_modifier()) {
                auto it_model_volume = lower_bound_by_predicate(model_volumes.begin(), model_volumes.end(), [&region](const ModelVolume *l){ return l->id() < region.model_volume->id(); });
                assert(it_model_volume != model_volumes.end() && (*it_model_volume)->id() == region.model_volume->id());
                if (region.model_volume->is_modifier() && it_model_volume != it_model_volume_modifier_last) {
                    // A modifier ModelVolume is visited for the first time.
                    // A visited modifier may not have had parent volume_regions created overlapping with some model parts or modifiers,
                    // if the visited modifier did not modify their properties. Now the visited modifier's configuration may have changed,
                    // which may require new regions to be created.
                    it_model_volume_modifier_last = it_model_volume;
                    int next_region_id = int(&region - layer_range.volume_regions.data());
                    const PrintObjectRegions::BoundingBox *bbox = find_volume_extents(layer_range, *region.model_volume);
                    assert(bbox);
                    for (int parent_region_id = next_region_id - 1; parent_region_id >= 0; -- parent_region_id) {
                        const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                        assert(parent_region.model_volume != region.model_volume);
                        if (parent_region.model_volume->is_model_part() || parent_region.model_volume->is_modifier()) {
                            // volume_regions are produced in decreasing order of parent volume_regions ids.
                            // Some regions may not have been generated the last time by generate_print_object_regions().
                            assert(next_region_id == int(layer_range.volume_regions.size()) ||
                                   layer_range.volume_regions[next_region_id].model_volume != region.model_volume ||
                                   layer_range.volume_regions[next_region_id].parent <= parent_region_id);
                            if (next_region_id < int(layer_range.volume_regions.size()) &&
                                layer_range.volume_regions[next_region_id].model_volume == region.model_volume &&
                                layer_range.volume_regions[next_region_id].parent == parent_region_id) {
                                // A parent region is already overridden.
                                ++ next_region_id;
                            } else if (PrintObjectRegions::BoundingBox parent_bbox = find_modifier_volume_extents(layer_range, parent_region_id); parent_bbox.intersects(*bbox))
                                // Such parent region does not exist. If it is needed, then we need to reslice.
                                // Only create new region for a modifier, which actually modifies config of it's parent.
                                if (PrintRegionConfig config = modifier_region_config(layer_range, parent_region_id, **it_model_volume, num_extruders);
                                    config != parent_region.region->config())
                                    // This modifier newly overrides a region, which it did not before. We need to reslice.
                                    return false;
                        }
                    }
                }
                PrintRegionConfig cfg = region.parent == -1 ?
                    region_config_from_model_volume(default_region_config, layer_range.config, **it_model_volume, num_extruders) :
                    modifier_region_config(layer_range, region.parent, **it_model_volume, num_extruders);
                // Override paint decides whether painted regions exist over this region at all, so a change of it
                // cannot be patched into the region in place.
                if (cfg.override_paint.value != region.region->config().override_paint.value)
                    return false;
                if (cfg != region.region->config()) {
                    // Region configuration changed.
                    if (print_region_ref_cnt(*region.region) == 0) {
                        // Region is referenced for the first time. Just change its parameters.
                        // Stop the background process before assigning new configuration to the regions.
                        t_config_option_keys diff = region.region->config().diff(cfg);
                        callback_invalidate(region.region->config(), cfg, diff);
                        region.region->config_apply_only(cfg, diff, false);
                    } else {
                        // Region is referenced multiple times, thus the region is being split. We need to reslice.
                        return false;
                    }
                }
                print_region_ref_inc(*region.region);
            }
    }

    // Verify and / or update PrintRegions produced by color painting.
    for (const PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges)
        for (const PrintObjectRegions::PaintedRegion &region : layer_range.painted_regions) {
            if (!paint_targets_parent_region(layer_range, region.parent))
                return false;
            const PrintObjectRegions::VolumeRegion &parent_region   = layer_range.volume_regions[region.parent];
            PrintRegionConfig                       cfg             = parent_region.region->config();
            // Image Row Phase 5a: mirrors generate_print_object_regions() - an ImageWeighted row
            // bound to the parent's wall_filament keeps that virtual id here too.
            if (! solid_infill_filament_is_image_row(mixed_mgr, cfg.wall_filament.value, num_physical_filaments))
                cfg.wall_filament.value = region.extruder_id;
            // Image Row Phase 3: mirrors generate_print_object_regions() - an ImageWeighted row
            // bound to the parent's solid_infill_filament keeps that virtual id here.
            if (! solid_infill_filament_is_image_row(mixed_mgr, cfg.solid_infill_filament.value, num_physical_filaments))
                cfg.solid_infill_filament.value = region.extruder_id;
            // EdgeSlicer surface filaments: mirrors generate_print_object_regions().
            paint_surface_filaments(cfg, int(region.extruder_id), mixed_mgr, num_physical_filaments);
            // Paint Depth Stage 2 (Task 3 item 2): mirrors generate_print_object_regions() -
            // sparse infill only follows the painted claim when paint_sparse_infill is active.
            // Orca #17314: an explicitly chosen sparse infill filament is kept; painting then only colors the surfaces.
            if (paint_sparse_infill && !has_explicit_sparse_infill_filament(layer_range, region.parent, default_region_config))
                cfg.sparse_infill_filament.value = region.extruder_id;
            // Per-nozzle process: as generate_print_object_regions() does, a painted role takes its own nozzle's settings
            // and width.
            restamp_painted_nozzle_region_values(cfg, parent_region.region->config());
            restamp_painted_nozzle_line_widths(cfg, parent_region.region->config());
            if (cfg != region.region->config()) {
                // Region configuration changed.
                if (print_region_ref_cnt(*region.region) == 0) {
                    // Region is referenced for the first time. Just change its parameters.
                    // Stop the background process before assigning new configuration to the regions.
                    t_config_option_keys diff = region.region->config().diff(cfg);
                    callback_invalidate(region.region->config(), cfg, diff);
                    region.region->config_apply_only(cfg, diff, false);
                } else {
                    // Region is referenced multiple times, thus the region is being split. We need to reslice.
                    return false;
                }
            }
            print_region_ref_inc(*region.region);
        }

    // Verify and / or update PrintRegions produced by fuzzy skin painting.
    for (const PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges) {
        for (const PrintObjectRegions::FuzzySkinPaintedRegion &region : layer_range.fuzzy_skin_painted_regions) {
            const PrintRegion &parent_print_region = *region.parent_print_object_region(layer_range);
            PrintRegionConfig  cfg                 = parent_print_region.config();
            if (cfg.fuzzy_skin.value != FuzzySkinType::Disabled_fuzzy) cfg.fuzzy_skin.value = FuzzySkinType::All;
            if (cfg != region.region->config()) {
                // Region configuration changed.
                if (print_region_ref_cnt(*region.region) == 0) {
                    // Region is referenced for the first time. Just change its parameters.
                    // Stop the background process before assigning new configuration to the regions.
                    t_config_option_keys diff = region.region->config().diff(cfg);
                    callback_invalidate(region.region->config(), cfg, diff);
                    region.region->config_apply_only(cfg, diff, false);
                } else {
                    // Region is referenced multiple times, thus the region is being split. We need to reslice.
                    return false;
                }
            }
            print_region_ref_inc(*region.region);
        }
    }

    // Lastly verify, whether some regions were not merged.
    {
        std::vector<const PrintRegion*> regions;
        regions.reserve(print_object_regions.all_regions.size());
        for (std::unique_ptr<PrintRegion> &region : print_object_regions.all_regions) {
            assert(print_region_ref_cnt(*region) > 0);
            regions.emplace_back(&(*region.get()));
        }
        std::sort(regions.begin(), regions.end(), [](const PrintRegion *l, const PrintRegion *r){ return l->config_hash() < r->config_hash(); });
        for (size_t i = 0; i < regions.size(); ++ i) {
            size_t hash = regions[i]->config_hash();
            size_t j = i;
            for (++ j; j < regions.size() && regions[j]->config_hash() == hash; ++ j)
                if (regions[i]->config() == regions[j]->config()) {
                    // Regions were merged. We need to reslice.
                    return false;
                }
        }
    }

    return true;
}

// Update caches of volume bounding boxes.
void update_volume_bboxes(
    std::vector<PrintObjectRegions::LayerRangeRegions>  &layer_ranges,
    std::vector<ObjectID>                               &cached_volume_ids,
    ModelVolumePtrs                                      model_volumes,
    const Transform3d                                   &object_trafo,
    const std::vector<Transform3d>                      &other_trafos,
    const float                                          offset)
{
    // output will be sorted by the order of model_volumes sorted by their ObjectIDs.
    model_volumes_sort_by_id(model_volumes);

    if (layer_ranges.size() == 1) {
        PrintObjectRegions::LayerRangeRegions &layer_range = layer_ranges.front();
        std::vector<PrintObjectRegions::VolumeExtents> volumes_old(std::move(layer_range.volumes));
        layer_range.volumes.reserve(model_volumes.size());
        for (const ModelVolume *model_volume : model_volumes)
            if (model_volume_solid_or_modifier(*model_volume)) {
                if (std::binary_search(cached_volume_ids.begin(), cached_volume_ids.end(), model_volume->id())) {
                    auto it = lower_bound_by_predicate(volumes_old.begin(), volumes_old.end(), [model_volume](PrintObjectRegions::VolumeExtents &l) { return l.volume_id < model_volume->id(); });
                    if (it != volumes_old.end() && it->volume_id == model_volume->id())
                        layer_range.volumes.emplace_back(*it);
                } else {
                    PrintObjectRegions::BoundingBox bbox =
                        transformed_its_bbox2d(model_volume->mesh().its, trafo_for_bbox(object_trafo, model_volume->get_matrix()), offset);
                    for (const Transform3d &other : other_trafos)
                        bbox.extend(transformed_its_bbox2d(model_volume->mesh().its, trafo_for_bbox(other, model_volume->get_matrix()), offset));
                    layer_range.volumes.push_back({ model_volume->id(), bbox });
                }
            }
    } else {
        std::vector<std::vector<PrintObjectRegions::VolumeExtents>> volumes_old;
        if (cached_volume_ids.empty())
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                layer_range.volumes.clear();
        else {
            volumes_old.reserve(layer_ranges.size());
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                volumes_old.emplace_back(std::move(layer_range.volumes));
        }

        std::vector<std::pair<PrintObjectRegions::BoundingBox, bool>> bboxes;
        std::vector<std::pair<PrintObjectRegions::BoundingBox, bool>> bboxes_other;
        std::vector<t_layer_height_range>                             ranges;
        ranges.reserve(layer_ranges.size());
        for (const PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges) {
            t_layer_height_range r = layer_range.layer_height_range;
            r.first  -= EPSILON;
            r.second += EPSILON;
            ranges.emplace_back(r);
        }
        for (const ModelVolume *model_volume : model_volumes)
            if (model_volume_solid_or_modifier(*model_volume)) {
                if (std::binary_search(cached_volume_ids.begin(), cached_volume_ids.end(), model_volume->id())) {
                    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges) {
                        const auto &vold = volumes_old[&layer_range - layer_ranges.data()];
                        auto it = lower_bound_by_predicate(vold.begin(), vold.end(), [model_volume](const PrintObjectRegions::VolumeExtents &l) { return l.volume_id < model_volume->id(); });
                        if (it != vold.end() && it->volume_id == model_volume->id())
                            layer_range.volumes.emplace_back(*it);
                    }
                } else {
                    transformed_its_bboxes_in_z_ranges(model_volume->mesh().its, trafo_for_bbox(object_trafo, model_volume->get_matrix()), ranges, bboxes, offset);
                    for (const Transform3d &other : other_trafos) {
                        transformed_its_bboxes_in_z_ranges(model_volume->mesh().its, trafo_for_bbox(other, model_volume->get_matrix()), ranges, bboxes_other, offset);
                        for (size_t i = 0; i < bboxes.size(); ++ i)
                            if (bboxes_other[i].second) {
                                if (bboxes[i].second)
                                    bboxes[i].first.extend(bboxes_other[i].first);
                                else
                                    bboxes[i] = bboxes_other[i];
                            }
                    }
                    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges)
                        if (auto &bbox = bboxes[&layer_range - layer_ranges.data()]; bbox.second)
                            layer_range.volumes.push_back({ model_volume->id(), bbox.first });
                }
            }
    }

    cached_volume_ids.clear();
    cached_volume_ids.reserve(model_volumes.size());
    for (const ModelVolume *v : model_volumes)
        if (model_volume_solid_or_modifier(*v))
            cached_volume_ids.emplace_back(v->id());
}

// Either a fresh PrintObject, or PrintObject regions were invalidated (merged, split).
// Generate PrintRegions from scratch.
static PrintObjectRegions* generate_print_object_regions(
    PrintObjectRegions                          *print_object_regions_old,
    const ModelVolumePtrs                       &model_volumes,
    const LayerRanges                           &model_layer_ranges,
    const PrintRegionConfig                     &default_region_config,
    const Transform3d                           &trafo,
    // Copies of another shape than trafo's.
    const std::vector<Transform3d>              &other_trafos,
    size_t                                       num_extruders,
    const float                                  xy_contour_compensation,
    const std::vector<unsigned int>             &painting_extruders,
    const bool                                   has_painted_fuzzy_skin,
    // Paint Depth Stage 2 (Task 3 item 2): whether a painted region's sparse infill should be
    // set to the painted extruder (true = today's behavior) or left at the parent (base)
    // region's filament. False only when paint_infill_override is unchecked AND paint depth
    // is actually bounded (see the call site in Print::apply for the gating).
    const bool                                   paint_sparse_infill,
    // Image Row Phase 3: the project's mixed-filament manager and the PHYSICAL filament
    // count, so the painted-region loop below can tell an ImageWeighted row's virtual id
    // apart from an ordinary filament id - see solid_infill_filament_is_image_row() above.
    const MixedFilamentManager                  &mixed_mgr,
    const size_t                                 num_physical_filaments)
{
    // Reuse the old object or generate a new one.
    auto out = print_object_regions_old ? std::unique_ptr<PrintObjectRegions>(print_object_regions_old) : std::make_unique<PrintObjectRegions>();
    auto &all_regions          = out->all_regions;
    auto &layer_ranges_regions = out->layer_ranges;

    all_regions.clear();

    bool reuse_old = print_object_regions_old && !print_object_regions_old->layer_ranges.empty();
    if (reuse_old && ! std::equal(model_layer_ranges.begin(), model_layer_ranges.end(), layer_ranges_regions.begin(), layer_ranges_regions.end(),
            [](const LayerRanges::LayerRange &range, const PrintObjectRegions::LayerRangeRegions &r) { return range.layer_height_range == r.layer_height_range; })) {
        // Orca #16491: the ranges carry the Z shrinkage compensation, which may have changed together with the volumes.
        out->clear();
        reuse_old = false;
    }

    if (reuse_old) {
        // Reuse old bounding boxes of some ModelVolumes and their ranges.
        // Verify that the old ranges match the new ranges.
        assert(model_layer_ranges.size() == layer_ranges_regions.size());
        for (const auto &range : model_layer_ranges) {
            PrintObjectRegions::LayerRangeRegions &r = layer_ranges_regions[&range - &*model_layer_ranges.begin()];
            assert(range.layer_height_range == r.layer_height_range);
            // If model::assign_copy() is called, layer_ranges_regions is copied thus the pointers to configs are lost.
            r.config = range.config;
            r.volume_regions.clear();
            r.painted_regions.clear();
            r.fuzzy_skin_painted_regions.clear();
        }
    } else {
        out->trafo_bboxes        = trafo;
        out->trafos_bboxes_other = other_trafos;
        layer_ranges_regions.reserve(model_layer_ranges.size());
        for (const auto &range : model_layer_ranges)
            layer_ranges_regions.push_back({ range.layer_height_range, range.config });
    }

    // EdgeSlicer print modes: Single / Copy / Mirror ignore the colour paint (print_mode_forced_filament()).
    const bool is_mm_painted = num_extruders > 1 && print_mode_forced_filament() == 0 &&
                               std::any_of(model_volumes.cbegin(), model_volumes.cend(), [](const ModelVolume *mv) { return mv->is_mm_painted(); });
    update_volume_bboxes(layer_ranges_regions, out->cached_volume_ids, model_volumes, out->trafo_bboxes, out->trafos_bboxes_other, is_mm_painted ? 0.f : std::max(0.f, xy_contour_compensation));

    std::vector<PrintRegion*> region_set;
    auto get_create_region = [&region_set, &all_regions](PrintRegionConfig &&config) -> PrintRegion* {
        size_t hash = config.hash();
        auto it = Slic3r::lower_bound_by_predicate(region_set.begin(), region_set.end(), [&config, hash](const PrintRegion* l) {
            return l->config_hash() < hash || (l->config_hash() == hash && l->config() < config); });
        if (it != region_set.end() && (*it)->config_hash() == hash && (*it)->config() == config)
            return *it;
        // Insert into a sorted array, it has O(n) complexity, but the calling algorithm has an O(n^2*log(n)) complexity anyways.
        all_regions.emplace_back(std::make_unique<PrintRegion>(std::move(config), hash, int(all_regions.size())));
        PrintRegion *region = all_regions.back().get();
        region_set.emplace(it, region);
        return region;
    };
    // Modifiers whose backward parent search came up empty - see the second pass after this loop.
    std::vector<const ModelVolume*> modifiers_without_parent;
    // Chain the regions in the order they are stored in the volumes list.
    for (int volume_id = 0; volume_id < int(model_volumes.size()); ++ volume_id) {
        const ModelVolume &volume = *model_volumes[volume_id];
        if (model_volume_solid_or_modifier(volume)) {
            for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions)
                if (const PrintObjectRegions::BoundingBox *bbox = find_volume_extents(layer_range, volume); bbox) {
                    if (volume.is_model_part()) {
                        // Add a model volume, assign an existing region or generate a new one.
                        layer_range.volume_regions.push_back({
                            &volume, -1,
                            get_create_region(region_config_from_model_volume(default_region_config, layer_range.config, volume, num_extruders)),
                            bbox
                        });
                    } else if (volume.is_negative_volume()) {
                        // Add a negative (subtractor) volume. Such volume has neither region nor parent volume assigned.
                        layer_range.volume_regions.push_back({ &volume, -1, nullptr, bbox });
                    } else {
                        assert(volume.is_modifier());
                        // Modifiers may be chained one over the other. Check for overlap, merge DynamicPrintConfigs.
                        bool added = false;
                        int  parent_model_part_id = -1;
                        for (int parent_region_id = int(layer_range.volume_regions.size()) - 1; parent_region_id >= 0; -- parent_region_id) {
                            const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                            const ModelVolume                      &parent_volume = *parent_region.model_volume;
                            if (parent_volume.is_model_part() || parent_volume.is_modifier())
                                if (PrintObjectRegions::BoundingBox parent_bbox = find_modifier_volume_extents(layer_range, parent_region_id); parent_bbox.intersects(*bbox)) {
                                    // Only create new region for a modifier, which actually modifies config of it's parent.
                                    if (PrintRegionConfig config = modifier_region_config(layer_range, parent_region_id, volume, num_extruders);
                                        config != parent_region.region->config()) {
                                        added = true;
                                        layer_range.volume_regions.push_back({ &volume, parent_region_id, get_create_region(std::move(config)), bbox });
                                    } else if (parent_model_part_id == -1 && parent_volume.is_model_part())
                                        parent_model_part_id = parent_region_id;
                                }
                        }
                        if (! added && parent_model_part_id >= 0)
                            // This modifier does not override any printable volume's configuration, however it may in the future.
                            // Store it so that verify_update_print_object_regions() will handle this modifier correctly if its configuration changes.
                            layer_range.volume_regions.push_back({ &volume, parent_model_part_id, layer_range.volume_regions[parent_model_part_id].region, bbox });
                        else if (! added && parent_model_part_id == -1 &&
                                 std::find(modifiers_without_parent.begin(), modifiers_without_parent.end(), &volume) == modifiers_without_parent.end())
                            // No parent at all: every part this modifier overlaps is listed AFTER it in
                            // ModelObject::volumes, so the backward search above saw nothing. Retry below,
                            // once the whole layer range has its regions. See the comment on that pass.
                            // Recorded once, though the miss can repeat across layer ranges.
                            modifiers_without_parent.push_back(&volume);
                    }
                }
            }
    }

    // Second chance for modifiers that found no parent above. The search above only walks BACKWARDS
    // through the volume_regions built so far, so a modifier listed before every part it overlaps -
    // which is easy to end up with, e.g. an SVG/Emboss modifier on an object whose part was added
    // later, or any reordering in the object list - attaches to nothing and is silently dropped.
    // Users expect a modifier to modify the part it visibly overlaps, whatever the list order.
    //
    // This runs as a separate pass, not as a forward search inside the loop above, to preserve the
    // invariant both verify_update_print_object_regions() and slices_to_regions() depend on: a
    // parent VolumeRegion always precedes its children in volume_regions. Appending here keeps that
    // true. A modifier that DID find an earlier overlapping parent above is untouched, so existing
    // behaviour is unchanged wherever it already worked.
    if (! modifiers_without_parent.empty())
        for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions)
            for (const ModelVolume *modifier : modifiers_without_parent) {
                const PrintObjectRegions::BoundingBox *bbox = find_volume_extents(layer_range, *modifier);
                if (! bbox)
                    continue;
                // Was it already attached in this layer range by the pass above? (A modifier can find a
                // parent in one layer range and none in another.)
                if (std::any_of(layer_range.volume_regions.begin(), layer_range.volume_regions.end(),
                                [modifier](const PrintObjectRegions::VolumeRegion &r) { return r.model_volume == modifier; }))
                    continue;
                // Attach to the LAST overlapping model part, matching the "later volumes win" convention
                // the rest of this code follows for overlapping volumes.
                int  parent_model_part_id = -1;
                bool added                = false;
                for (int parent_region_id = int(layer_range.volume_regions.size()) - 1; parent_region_id >= 0; -- parent_region_id) {
                    const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                    if (! parent_region.model_volume->is_model_part() || parent_region.region == nullptr)
                        continue;
                    if (PrintObjectRegions::BoundingBox parent_bbox = find_modifier_volume_extents(layer_range, parent_region_id); parent_bbox.intersects(*bbox)) {
                        if (PrintRegionConfig config = modifier_region_config(layer_range, parent_region_id, *modifier, num_extruders);
                            config != parent_region.region->config()) {
                            added = true;
                            layer_range.volume_regions.push_back({ modifier, parent_region_id, get_create_region(std::move(config)), bbox });
                        } else if (parent_model_part_id == -1)
                            parent_model_part_id = parent_region_id;
                    }
                }
                if (! added && parent_model_part_id >= 0)
                    // Overlaps a part but overrides nothing (yet). Store the alias, exactly as the pass
                    // above does, so verify_update_print_object_regions() reslices if that changes.
                    layer_range.volume_regions.push_back({ modifier, parent_model_part_id, layer_range.volume_regions[parent_model_part_id].region, bbox });
            }

    // Finally add painting regions.
    for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions) {
        for (unsigned int painted_extruder_id : painting_extruders)
            for (int parent_region_id = 0; parent_region_id < int(layer_range.volume_regions.size()); ++ parent_region_id)
                if (const PrintObjectRegions::VolumeRegion &parent_region = layer_range.volume_regions[parent_region_id];
                    paint_targets_parent_region(layer_range, parent_region_id)) {
                    PrintRegionConfig cfg = parent_region.region->config();
                    // Image Row Phase 5a: the same rule for the WALLS. A row bound to this part's
                    // wall_filament samples the image along the outer wall at nozzle resolution,
                    // which is finer than the facet paint that made this painted region; keeping
                    // the virtual id is what lets ImageRowWalls.cpp find the row on the painted
                    // regions that own the walls near the painted faces. What the row does not
                    // colour still prints the painted id: image_row_base_filament() looks this
                    // painted region's extruder up, so inner walls keep the paint.
                    const bool keep_image_row_wall =
                        solid_infill_filament_is_image_row(mixed_mgr, cfg.wall_filament.value, num_physical_filaments);
                    if (! keep_image_row_wall)
                        cfg.wall_filament.value = painted_extruder_id;
                    const int expected_wall_filament = cfg.wall_filament.value;
                    // Image Row Phase 3: an ImageWeighted row bound to this part's own
                    // solid_infill_filament outranks the paint for TOP SOLID INFILL - the row
                    // samples the same image at nozzle resolution, which is strictly finer
                    // than the facet-resolution paint that produced this painted region in the
                    // first place. Keeping the virtual id here is what lets Fill.cpp's
                    // image_row_configured_virtual_id() find the row on the painted regions
                    // that own nearly all of the painted top surface. Walls and sparse infill
                    // are untouched by the row and still follow the painted physical id.
                    const bool keep_image_row_solid_infill =
                        solid_infill_filament_is_image_row(mixed_mgr, cfg.solid_infill_filament.value,
                                                          num_physical_filaments);
                    if (! keep_image_row_solid_infill)
                        cfg.solid_infill_filament.value = painted_extruder_id;
                    // EdgeSlicer surface filaments: the painted skins and outer wall print with the paint.
                    paint_surface_filaments(cfg, int(painted_extruder_id), mixed_mgr, num_physical_filaments);
                    // Read before get_create_region() moves `cfg` out from under us.
                    const int expected_solid_infill_filament = cfg.solid_infill_filament.value;
                    // Paint Depth Stage 2 (Task 3 item 2): sparse infill only follows the
                    // painted claim when paint_sparse_infill is active; otherwise it keeps
                    // whatever cfg already inherited from the parent (base) region above -
                    // walls and solid infill (which can be visible on top surfaces) always
                    // stay painted regardless.
                    // Orca #17314: keep an explicit sparse infill filament even when paint_sparse_infill is on.
                    const bool paint_this_sparse = paint_sparse_infill &&
                        !has_explicit_sparse_infill_filament(layer_range, parent_region_id, default_region_config);
                    const unsigned int expected_sparse_infill_filament =
                        paint_this_sparse ? painted_extruder_id : cfg.sparse_infill_filament.value;
                    if (paint_this_sparse)
                        cfg.sparse_infill_filament.value = painted_extruder_id;
                    // Per-nozzle process: the parent's widths were stamped for the parent's filaments; a role the
                    // paint moved to another nozzle takes that nozzle's width (no-op without per-nozzle processes).
                    // Its region settings too (wall loops, infill pattern...): the parent's were stamped for the
                    // parent's tool. Settings first, so the widths see the painted region's own solid infill role.
                    restamp_painted_nozzle_region_values(cfg, parent_region.region->config());
                    restamp_painted_nozzle_line_widths(cfg, parent_region.region->config());
                    // Keep PrintRegion config-interned. If a painted target resolves to the same
                    // config as its parent, alias it instead of creating a duplicate PrintRegion.
                    PrintRegion *painted_region = get_create_region(std::move(cfg));
                    if (painted_region->config().wall_filament.value != expected_wall_filament ||
                        painted_region->config().solid_infill_filament.value != expected_solid_infill_filament ||
                        painted_region->config().sparse_infill_filament.value != expected_sparse_infill_filament) {
                        BOOST_LOG_TRIVIAL(warning) << "Painted region filament mismatch"
                                                   << " requested_extruder_id=" << painted_extruder_id
                                                   << " wall_filament=" << painted_region->config().wall_filament.value
                                                   << " solid_infill_filament=" << painted_region->config().solid_infill_filament.value
                                                   << " sparse_infill_filament=" << painted_region->config().sparse_infill_filament.value
                                                   << " expected_sparse_infill_filament=" << expected_sparse_infill_filament
                                                   << " parent_region_id=" << parent_region_id
                                                   << " parent_print_region_id=" << parent_region.region->print_object_region_id()
                                                   << " painted_print_region_id=" << painted_region->print_object_region_id();
                    }
                    layer_range.painted_regions.push_back({ painted_extruder_id, parent_region_id, painted_region });
                }
        // Sort the regions by parent region::print_object_region_id() and extruder_id to help the slicing algorithm when applying MM segmentation.
        std::sort(layer_range.painted_regions.begin(), layer_range.painted_regions.end(), [&layer_range](auto &l, auto &r) {
            int lid = layer_range.volume_regions[l.parent].region->print_object_region_id();
            int rid = layer_range.volume_regions[r.parent].region->print_object_region_id();
            return lid < rid || (lid == rid && l.extruder_id < r.extruder_id); });
    }

    if (has_painted_fuzzy_skin) {
        using FuzzySkinParentType = PrintObjectRegions::FuzzySkinPaintedRegion::ParentType;

        for (PrintObjectRegions::LayerRangeRegions &layer_range : layer_ranges_regions) {
            // FuzzySkinPaintedRegion can override different parts of the Layer than PaintedRegions,
            // so FuzzySkinPaintedRegion has to point to both VolumeRegion and PaintedRegion.
            for (int parent_volume_region_id = 0; parent_volume_region_id < int(layer_range.volume_regions.size()); ++parent_volume_region_id) {
                if (const PrintObjectRegions::VolumeRegion &parent_volume_region = layer_range.volume_regions[parent_volume_region_id]; parent_volume_region.model_volume->is_model_part() || parent_volume_region.model_volume->is_modifier()) {
                    PrintRegionConfig cfg = parent_volume_region.region->config();
                    if (cfg.fuzzy_skin.value != FuzzySkinType::Disabled_fuzzy) cfg.fuzzy_skin.value = FuzzySkinType::All;
                    layer_range.fuzzy_skin_painted_regions.push_back({FuzzySkinParentType::VolumeRegion, parent_volume_region_id, get_create_region(std::move(cfg))});
                }
            }

            for (int parent_painted_regions_id = 0; parent_painted_regions_id < int(layer_range.painted_regions.size()); ++parent_painted_regions_id) {
                const PrintObjectRegions::PaintedRegion &parent_painted_region = layer_range.painted_regions[parent_painted_regions_id];

                PrintRegionConfig cfg = parent_painted_region.region->config();
                if (cfg.fuzzy_skin.value != FuzzySkinType::Disabled_fuzzy) cfg.fuzzy_skin.value = FuzzySkinType::All;
                layer_range.fuzzy_skin_painted_regions.push_back({FuzzySkinParentType::PaintedRegion, parent_painted_regions_id, get_create_region(std::move(cfg))});
            }

            // Sort the regions by parent region::print_object_region_id() to help the slicing algorithm when applying fuzzy skin segmentation.
            std::sort(layer_range.fuzzy_skin_painted_regions.begin(), layer_range.fuzzy_skin_painted_regions.end(), [&layer_range](auto &l, auto &r) {
                return l.parent_print_object_region_id(layer_range) < r.parent_print_object_region_id(layer_range);
            });
        }
    }

    return out.release();
}

static inline void append_unique_painted_extruder(std::vector<unsigned int> &painting_extruders,
                                                  unsigned int                extruder_id,
                                                  size_t                      num_physical_extruders)
{
    if (extruder_id < 1 || extruder_id > num_physical_extruders)
        return;
    if (std::find(painting_extruders.begin(), painting_extruders.end(), extruder_id) == painting_extruders.end())
        painting_extruders.emplace_back(extruder_id);
}

static void append_mixed_component_extruders(const MixedFilamentManager &mixed_mgr,
                                             unsigned int                state_id,
                                             size_t                      num_physical_extruders,
                                             std::vector<unsigned int>  &painting_extruders)
{
    if (state_id <= num_physical_extruders)
        return;

    const MixedFilament *mixed_row = mixed_mgr.mixed_filament_from_id(state_id, num_physical_extruders);
    if (mixed_row == nullptr || !mixed_row->enabled)
        return;

    // Pre-create painted target regions for every physical filament a mixed row
    // may resolve to. apply_mm_segmentation can then collapse ordinary mixed
    // channels onto the active physical tool for a layer without losing the
    // destination region.
    append_unique_painted_extruder(painting_extruders, mixed_row->component_a, num_physical_extruders);
    append_unique_painted_extruder(painting_extruders, mixed_row->component_b, num_physical_extruders);

    for (unsigned int id : MixedFilamentManager::decode_gradient_component_ids(mixed_row->gradient_component_ids, num_physical_extruders))
        append_unique_painted_extruder(painting_extruders, id, num_physical_extruders);

    {
        const std::string flattened = MixedFilamentManager::normalize_manual_pattern(mixed_row->manual_pattern);
        if (!flattened.empty()) {
            const std::vector<std::string> group_strs = MixedFilamentManager::split_pattern_groups(flattened);
            for (const std::string &group : group_strs) {
                const std::vector<std::string> tokens =
                    MixedFilamentManager::split_pattern_group_to_tokens(group, num_physical_extruders);
                for (const std::string &token : tokens) {
                    const unsigned int extruder_id =
                        MixedFilamentManager::physical_filament_from_token(token, *mixed_row, num_physical_extruders);
                    append_unique_painted_extruder(painting_extruders, extruder_id, num_physical_extruders);
                }
            }
        }
    }
}

static bool painted_region_targets_match(const PrintObjectRegions           &print_object_regions,
                                         const std::vector<unsigned int>    &painting_extruders)
{
    std::vector<unsigned int> expected_extruders = painting_extruders;
    std::sort(expected_extruders.begin(), expected_extruders.end());
    expected_extruders.erase(std::unique(expected_extruders.begin(), expected_extruders.end()), expected_extruders.end());

    for (const PrintObjectRegions::LayerRangeRegions &layer_range : print_object_regions.layer_ranges) {
        std::vector<std::pair<int, unsigned int>> expected_targets;
        expected_targets.reserve(layer_range.volume_regions.size() * expected_extruders.size());

        for (int parent_region_id = 0; parent_region_id < int(layer_range.volume_regions.size()); ++parent_region_id) {
            if (paint_targets_parent_region(layer_range, parent_region_id)) {
                for (unsigned int extruder_id : expected_extruders)
                    expected_targets.emplace_back(parent_region_id, extruder_id);
            }
        }

        std::vector<std::pair<int, unsigned int>> actual_targets;
        actual_targets.reserve(layer_range.painted_regions.size());
        for (const PrintObjectRegions::PaintedRegion &painted_region : layer_range.painted_regions)
            actual_targets.emplace_back(painted_region.parent, painted_region.extruder_id);

        std::sort(expected_targets.begin(), expected_targets.end());
        std::sort(actual_targets.begin(), actual_targets.end());
        if (actual_targets != expected_targets)
            return false;
    }

    return true;
}

static bool same_layer_pointillism_enabled(const MixedFilamentManager &mixed_mgr)
{
    // Deprecated: same-layer pointillism is disabled and will be removed.
#if 0
    for (const MixedFilament &mf : mixed_mgr.mixed_filaments())
        if (mf.enabled && mf.distribution_mode == int(MixedFilament::SameLayerPointillisme))
            return true;
#endif
    (void)mixed_mgr;
    return false;
}

// Orca: The shrinkage compensation is baked into the PrintObject transformations, so it has to be known before apply()
// creates them. Derive it from the filaments the new model prints with instead of from the existing PrintObjects and
// their regions, which do not exist yet on the first apply(). Every feature filament of every part, height range and
// modifier counts, whether the feature ends up printing or not, so filaments that disagree switch the compensation
// off rather than letting a wrong compensation through.
void Print::update_shrinkage_compensation(size_t num_extruders)
{
    const auto set_compensation = [this](unsigned int extruder) {
        // 100% from the user is the equivalent to 0 in orca.
        const double xy_compensation = 100.0 / m_config.filament_shrink.get_at(extruder);
        const double z_compensation  = 100.0 / m_config.filament_shrinkage_compensation_z.get_at(extruder);
        m_shrinkage_compensation = { xy_compensation, xy_compensation, z_compensation };
    };
    const auto same_shrinkage = [this](unsigned int a, unsigned int b) {
        return m_config.filament_shrink.get_at(a) == m_config.filament_shrink.get_at(b) &&
               m_config.filament_shrinkage_compensation_z.get_at(a) == m_config.filament_shrinkage_compensation_z.get_at(b);
    };
    // Usually all filaments share the same shrinkage, then it does not matter which of them print.
    bool uniform = true;
    for (unsigned int extruder = 1; extruder < num_extruders && uniform; ++ extruder)
        uniform = same_shrinkage(0, extruder);
    if (uniform) {
        m_same_shrinkage_compensations = true;
        set_compensation(0);
        return;
    }

    const size_t num_filaments = m_mixed_filament_mgr.total_filaments(num_extruders);
    std::vector<unsigned int> extruders;
    const auto append_feature_extruders = [num_filaments, &extruders](const PrintRegionConfig &config) {
        for (int id : { config.wall_filament.value, config.outer_wall_filament.value,
                        config.sparse_infill_filament.value, config.solid_infill_filament.value,
                        config.top_surface_filament.value, config.bottom_surface_filament.value, config.ironing_filament.value }) {
            if (id <= 0)
                continue; // outer_wall_filament / top_surface_filament / bottom_surface_filament 0 follow the walls
            const unsigned int i = (unsigned int)std::max(0, id - 1);
            extruders.emplace_back(i >= num_filaments ? 0 : i);
        }
    };
    for (const ModelObject *model_object : m_model.objects) {
        if (std::none_of(model_object->instances.begin(), model_object->instances.end(), [](const ModelInstance *mi) { return mi->is_printable(); }))
            continue;
        const PrintObjectConfig object_config = PrintObject::object_config_from_model_object(m_default_object_config, *model_object, num_filaments);
        if (PrintObject::has_support_material(object_config)) {
            append_support_extruders(object_config, (unsigned int)num_filaments, extruders);
            // Support groups: a filament only a group's interface prints with is used too (never in a print mode).
            if (print_mode_forced_filament() == 0)
                append(extruders, PrintObject::support_group_interface_extruders(*model_object, object_config.support_interface_filament.value,
                                                                                 (unsigned int)num_filaments));
        } else if (PrintObject::has_support_addons(object_config) && object_config.support_filament != 0) {
            // Stabilizers or fins without supports print with the support filament; 0 follows the object.
            unsigned int i = (unsigned int)object_config.support_filament - 1;
            extruders.emplace_back((i >= num_filaments) ? 0 : i);
        }
        // Orca #18065: painted all over, the object prints only its painted filaments, not its own one.
        // A painted mixed slot is expanded to its physical components below, with the rest.
        if (this->append_painted_everywhere_extruders(object_config, *model_object, extruders))
            continue;
        std::vector<const ModelVolume*> modifiers;
        std::copy_if(model_object->volumes.begin(), model_object->volumes.end(), std::back_inserter(modifiers), [](const ModelVolume *mv) { return mv->is_modifier(); });
        for (const ModelVolume *part : model_object->volumes) {
            if (! part->is_model_part())
                continue;
            std::vector<PrintRegionConfig> parents { region_config_from_model_volume(m_default_region_config, nullptr, *part, num_filaments) };
            for (const auto &[range, range_config] : model_object->layer_config_ranges)
                parents.emplace_back(region_config_from_model_volume(m_default_region_config, &range_config.get(), *part, num_filaments));
            for (const PrintRegionConfig &parent : parents) {
                append_feature_extruders(parent);
                for (const ModelVolume *modifier : modifiers)
                    append_feature_extruders(region_config_from_model_volume(parent, nullptr, *modifier, num_filaments));
            }
        }
        append_model_object_extruders(*model_object, extruders);
    }
    this->append_tool_change_extruders(extruders);
    // A mixed slot prints with its physical components.
    m_mixed_filament_mgr.expand_0based_extruder_ids(extruders, num_extruders);
    // The wipe tower filament may also be flushed into the objects.
    this->append_wipe_tower_extruder(extruders);
    m_mixed_filament_mgr.expand_0based_extruder_ids(extruders, num_extruders);

    m_same_shrinkage_compensations = ! extruders.empty() &&
        std::all_of(extruders.begin(), extruders.end(), [&](unsigned int extruder) { return same_shrinkage(extruders.front(), extruder); });
    m_shrinkage_compensation = Vec3d::Ones();
    if (m_same_shrinkage_compensations)
        set_compensation(extruders.front());
}

bool Print::install_pending_extruder_filament_info_unguarded()
{
    if (!m_extruder_filament_info_pending)
        return false;
    bool invalidated = false;
    if (FilamentGroupUtils::machine_filaments_changed(m_extruder_filament_info, m_pending_extruder_filament_info)) {
        // Both steps are attempted on purpose, and the result is true only when one was actually
        // taken back, so a print that is already invalid stays unchanged.
        const bool wipe_tower_invalidated = this->invalidate_step(psWipeTower);
        const bool skirt_brim_invalidated = this->invalidate_step(psSkirtBrim);
        invalidated = wipe_tower_invalidated || skirt_brim_invalidated;
        if (invalidated)
            BOOST_LOG_TRIVIAL(warning) << "Print: plate " << m_plate_index + 1 << " filament grouping invalidated: the printer's loaded filaments changed";
    }
    m_extruder_filament_info         = std::move(m_pending_extruder_filament_info);
    m_pending_extruder_filament_info = {};
    m_extruder_filament_info_pending = false;
    return invalidated;
}

bool Print::install_pending_extruder_filament_info()
{
    std::scoped_lock<std::mutex> lock(this->state_mutex());
    return this->install_pending_extruder_filament_info_unguarded();
}

// The settings of this print with nothing in them that follows a filament map, for decide_filament_map().
static PrintConfig config_without_filament_map(DynamicPrintConfig full_config, const PrintConfig &applied)
{
    const auto *diameters = full_config.option<ConfigOptionFloats>("filament_diameter");
    full_config.set_key_value("filament_map", new ConfigOptionInts(std::vector<int>(diameters != nullptr ? diameters->values.size() : 1, 1)));
    strip_visual_only_options(full_config);
    resolve_printer_extruder_variants(full_config);
    apply_nozzle_diameter_override(full_config);
    resolve_filament_nozzle_variants(full_config);
    realign_nozzle_filament_values(full_config);
    PrintConfig config;
    config.apply(full_config, true);
    // As apply() settled them.
    config.wipe_tower_rotation_angle.value = applied.wipe_tower_rotation_angle.value;
    config.enable_prime_tower.value        = applied.enable_prime_tower.value;
    return config;
}

Print::ApplyStatus Print::apply(const Model &model, DynamicPrintConfig full_config)
{
    // A flushing volume table with a row for fewer filaments than the project has would be read past its end below (tool
    // ordering, prime tower, G-code). No-op on a table the GUI keeps, or the command line has completed already.
    complete_flush_volumes(full_config);
    bool before_cut = false;
    if (has_nozzle_diameter_override(full_config)) {
        DynamicPrintConfig sized = full_config;
        apply_nozzle_diameter_override(sized);
        before_cut = automatic_map_before_cut(sized, effective_nozzle_diameters(sized).size());
    } else
        before_cut = automatic_map_before_cut(full_config, effective_nozzle_diameters(full_config).size());
    if (!before_cut) {
        m_filament_map_decision.reset();
        return this->apply_with_map(model, std::move(full_config), {});
    }

    // The nozzles differ, so the plate must be cut for the map it will print with (FilamentMapDecision.hpp). The decision
    // needs the objects and regions apply() makes: apply with the last decided map, decide, and apply again when that gives
    // another map. An unchanged plate takes one pass.
    std::vector<int> asked;
    if (const auto *map = full_config.option<ConfigOptionInts>("filament_map"))
        asked = map->values;
    const auto *diameters      = full_config.option<ConfigOptionFloats>("filament_diameter");
    const bool  have_last      = diameters != nullptr && m_decided_filament_map.size() == diameters->values.size() && !diameters->values.empty();
    const std::vector<int> last  = have_last ? m_decided_filament_map : std::vector<int>();
    const std::vector<int> first = have_last ? last : asked;
    const auto  with_map       = [&full_config](const std::vector<int> &map) {
        DynamicPrintConfig config = full_config;
        if (!map.empty())
            config.set_key_value("filament_map", new ConfigOptionInts(map));
        return config;
    };

    const ApplyStatus status = this->apply_with_map(model, with_map(first), last);
    if (m_objects.empty())
        return status;
    if (!m_filament_map_decision)
        m_filament_map_decision = std::make_shared<FilamentMapDecisionCache>();
    std::vector<int> decided;
    try {
        decided = decide_filament_map(*this, config_without_filament_map(full_config, m_config), *m_filament_map_decision);
    } catch (const std::exception &e) {
        // The grouping refuses the plate; it says why when the plate is sliced.
        BOOST_LOG_TRIVIAL(warning) << "filament map not decided before slicing: " << e.what();
    }
    if (decided == last)
        return status;
    std::vector<std::string> changed = m_last_apply_changed_keys;
    const ApplyStatus        again   = this->apply_with_map(model, with_map(decided.empty() ? asked : decided), decided);
    append(m_last_apply_changed_keys, std::move(changed));
    sort_remove_duplicates(m_last_apply_changed_keys);
    return std::max(status, again);
}

Print::ApplyStatus Print::apply_with_map(const Model &model, DynamicPrintConfig new_full_config, const std::vector<int> &decided)
{
#ifdef _DEBUG
    check_model_ids_validity(model);
#endif /* _DEBUG */

    //BBS: add more logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", Line %1%: enter")%__LINE__;
    // Visual-only keys (multi-colour filament split / angle / twist) never reach the slicer: dropped
    // before anything below reads, compares or stores the config, so they cannot change G-code or
    // invalidate a step. tests/design_multicolour_filament_view.md 6.1.
    strip_visual_only_options(new_full_config);
    // Normalize the config.
    // Per-variant retraction vectors (the printer preset keeps every variant) become one value per tool.
    // Flow variants PR 1: on a mixed-drive grouping machine (X2D) every slot is kept first, so the values can follow
    // the filament map that is final only further down (the sliced map kept below, or the grouping's own).
    std::shared_ptr<const DynamicPrintConfig> printer_variant_layout = make_printer_variant_layout(new_full_config);
    resolve_printer_extruder_variants(new_full_config);
    // Per-nozzle process P7: the nozzle size each tool carries in this project (nozzle_diameter_override) becomes its
    // nozzle_diameter before anything reads it. No-op without an override.
    apply_nozzle_diameter_override(new_full_config);
    // Per-nozzle process P4: a filament's values for the nozzle it prints on (filament_nozzle_variants) become its
    // own values, so every reader and the G-code's config block see what is printed.
    // The slice reads the map from the settings, so a short one is made whole there.
    if (auto *map = new_full_config.option<ConfigOptionInts>("filament_map"); map != nullptr)
        map->values = whole_filament_map(new_full_config);
    resolve_filament_nozzle_variants(new_full_config);
    // Chip-scope fix (2026-11-04): the per-filament per-nozzle values were filled for the filament map the settings had; the
    // plate's own map (applied after that fill) may put a filament on another nozzle. Its values follow it. No-op otherwise.
    realign_nozzle_filament_values(new_full_config);
    // Per-nozzle process P6: every line width for the nozzle that prints it (explicit per-nozzle widths, mm widths
    // scaled to the nozzle's size on a printer with mixed sizes). No-op with one nozzle size.
    resolve_nozzle_line_widths(new_full_config);
    // Mixed color sublayer: a mixed filament reads its components' nozzle entries. No-op without mixed filaments.
    extend_nozzle_filament_values_to_mixed(new_full_config);
    // Only WipeTower2 rotates; the Bambu Lab (Type1) tower is always printed unrotated, as the
    // greyed-out Process field and the inert Rotate tool show. The CLI sets is_BBL_printer() after
    // apply(), so printer_model decides too (resolve_wipe_tower_type).
    if (auto *angle = new_full_config.option<ConfigOptionFloat>("wipe_tower_rotation_angle");
        angle != nullptr && angle->value != 0. &&
        (m_isBBLPrinter || resolve_wipe_tower_type(new_full_config) == WipeTowerType::Type1))
        angle->value = 0.;
	new_full_config.option("print_settings_id",            true);
	new_full_config.option("filament_settings_id",         true);
	new_full_config.option("printer_settings_id",          true);
    // Ensure newly introduced dithering keys are present so in-session updates are detected.
    new_full_config.option("dithering_z_step_size", true);
    new_full_config.option("dithering_local_z_mode", true);
    new_full_config.option("enable_mixed_color_sublayer", true);
    new_full_config.option("dithering_local_z_whole_objects", true);
    new_full_config.option("dithering_local_z_infill", true);
    new_full_config.option("dithering_local_z_direct_multicolor", true);
    new_full_config.option("dithering_step_painted_zones_only", true);
    new_full_config.option("mixed_filament_gradient_mode", true);
    new_full_config.option("mixed_filament_height_lower_bound", true);
    new_full_config.option("mixed_filament_height_upper_bound", true);
    new_full_config.option("mixed_filament_advanced_dithering", true);
    new_full_config.option("mixed_filament_pointillism_pixel_size", true);
    new_full_config.option("mixed_filament_pointillism_line_gap", true);
    new_full_config.option("mixed_filament_component_bias_enabled", true);
    new_full_config.option("mixed_filament_surface_indentation", true);
    new_full_config.option("mixed_filament_region_collapse", true);
    new_full_config.option("mixed_filament_definitions", true);
    m_config.option("dithering_z_step_size", true);
    m_config.option("dithering_local_z_mode", true);
    m_config.option("enable_mixed_color_sublayer", true);
    m_config.option("dithering_local_z_whole_objects", true);
    m_config.option("dithering_local_z_infill", true);
    m_config.option("dithering_local_z_direct_multicolor", true);
    m_config.option("dithering_step_painted_zones_only", true);
    m_config.option("mixed_filament_gradient_mode", true);
    m_config.option("mixed_filament_height_lower_bound", true);
    m_config.option("mixed_filament_height_upper_bound", true);
    m_config.option("mixed_filament_advanced_dithering", true);
    m_config.option("mixed_filament_pointillism_pixel_size", true);
    m_config.option("mixed_filament_pointillism_line_gap", true);
    m_config.option("mixed_filament_component_bias_enabled", true);
    m_config.option("mixed_filament_surface_indentation", true);
    m_config.option("mixed_filament_region_collapse", true);
    m_config.option("mixed_filament_definitions", true);
    m_default_object_config.option("dithering_z_step_size", true);
    m_default_object_config.option("dithering_local_z_mode", true);
    m_default_object_config.option("enable_mixed_color_sublayer", true);
    m_default_object_config.option("dithering_local_z_whole_objects", true);
    m_default_object_config.option("dithering_local_z_infill", true);
    m_default_object_config.option("dithering_local_z_direct_multicolor", true);
    m_default_object_config.option("dithering_step_painted_zones_only", true);
    m_default_object_config.option("mixed_filament_gradient_mode", true);
    m_default_object_config.option("mixed_filament_height_lower_bound", true);
    m_default_object_config.option("mixed_filament_height_upper_bound", true);
    m_default_object_config.option("mixed_filament_advanced_dithering", true);
    m_default_object_config.option("mixed_filament_pointillism_pixel_size", true);
    m_default_object_config.option("mixed_filament_pointillism_line_gap", true);
    m_default_object_config.option("mixed_filament_component_bias_enabled", true);
    m_default_object_config.option("mixed_filament_surface_indentation", true);
    m_default_object_config.option("mixed_filament_region_collapse", true);
    m_default_object_config.option("mixed_filament_definitions", true);
    // EdgeSlicer print modes (print_mode_support printers): Single / Copy / Mirror slice with one filament, so no prime
    // tower; Copy / Mirror take their exclusion area as bed_exclude_area. No-op in Multi and on every other printer.
    const PrintModeState new_print_mode = resolve_print_mode(new_full_config);
    apply_print_mode_to_config(new_print_mode, new_full_config);
    // BBS
    int used_filaments = this->extruders(true).size();
    const bool requested_enable_prime_tower =
        new_full_config.option<ConfigOptionBool>("enable_prime_tower") != nullptr &&
        new_full_config.option<ConfigOptionBool>("enable_prime_tower")->value;

    //new_full_config.normalize_fdm(used_filaments);
    new_full_config.normalize_fdm_1();
    t_config_option_keys changed_keys = new_full_config.normalize_fdm_2(int(this->printed_copies_count()), used_filaments);
    if (changed_keys.size() > 0) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got changed_keys, size=%1%")%changed_keys.size();
        for (int i = 0; i < changed_keys.size(); i++)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", i=%1%, key=%2%")%i %changed_keys[i];
        }
    }
    const ConfigOption* enable_support_option = new_full_config.option("enable_support");
    if (enable_support_option && enable_support_option->getBool())
        m_support_used = true;
    else
        m_support_used = false;

    {
        const auto& o = model.objects;
        const auto opt_has_scarf_joint_seam = [](const DynamicConfig& c) {
            return c.has("seam_slope_type") && c.opt_enum<SeamScarfType>("seam_slope_type") != SeamScarfType::None;
        };
        const bool has_scarf_joint_seam = std::any_of(o.begin(), o.end(), [&new_full_config, &opt_has_scarf_joint_seam](ModelObject* obj) {
            // Read the enum through the base option + virtual getInt(): the value may be
            // stored as ConfigOptionEnumGeneric (DynamicConfig), where a typed downcast is UB.
            const ConfigOption* seam_slope_opt = obj->config.has("seam_slope_type") ?
                obj->config.option("seam_slope_type") : new_full_config.option("seam_slope_type");
            return (seam_slope_opt != nullptr && static_cast<SeamScarfType>(seam_slope_opt->getInt()) != SeamScarfType::None) ||
                   std::any_of(obj->volumes.begin(), obj->volumes.end(), [&opt_has_scarf_joint_seam](const ModelVolume* v) { return opt_has_scarf_joint_seam(v->config.get());}) ||
                   std::any_of(obj->layer_config_ranges.begin(), obj->layer_config_ranges.end(), [&opt_has_scarf_joint_seam](const auto& r) { return opt_has_scarf_joint_seam(r.second.get());});
        });

        if (has_scarf_joint_seam) {
            new_full_config.set("has_scarf_joint_seam", true);
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ", has_scarf_joint_seam:" << has_scarf_joint_seam;
    }

    // Orca #17774: a plate's filament maps can be longer than the filament list after a printer
    // switch removes filaments. Cut them to the filament count so the flush reorder does not
    // read past the end of the list. A map that is already the right length is not changed.
    // This works on this print's copy of the config; readers of the plate/project config are
    // not changed. Run before the #17476 nozzle clamp and keep_sliced_filament_map so the
    // input snapshot is the shortened map.
    if (const auto *diameter_opt = new_full_config.option<ConfigOptionFloats>("filament_diameter")) {
        if (!diameter_opt->values.empty()) {
            const size_t filament_count = diameter_opt->values.size();
            const char *const map_keys[] = { "filament_map", "filament_volume_map", "filament_nozzle_map" };
            for (const char *key : map_keys) {
                if (auto *map_opt = new_full_config.option<ConfigOptionInts>(key)) {
                    if (map_opt->values.size() > filament_count)
                        map_opt->values.resize(filament_count);
                }
            }
        }
    }

    // Orca #17476: a value outside [1, nozzle count] means nozzle 1. Normalize it here so the
    // slicing engine only sees in-range values. This works on this print's copy of the config;
    // readers of the plate/project config are not changed. Run before keep_sliced_filament_map
    // so the input snapshot is the clamped map.
    if (auto *filament_map_opt = new_full_config.option<ConfigOptionInts>("filament_map")) {
        const auto *nozzle_diameter_opt = new_full_config.option<ConfigOptionFloats>("nozzle_diameter");
        const int   nozzle_count        = nozzle_diameter_opt ? std::max(1, static_cast<int>(nozzle_diameter_opt->values.size())) : 1;
        bool        out_of_range        = false;
        for (int &nozzle : filament_map_opt->values)
            if (nozzle < 1 || nozzle > nozzle_count) {
                nozzle       = 1;
                out_of_range = true;
            }
        if (out_of_range)
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": filament_map names a nozzle outside 1.." << nozzle_count
                                     << ", using nozzle 1 for those filaments";
    }

    // Ultra (dual-nozzle): filament_map is the grouping's input, but the slice overwrites the Print's copy
    // (m_config and m_full_print_config) with the map the grouping computed. Compare the incoming map with
    // the input the current result was sliced from: unchanged input keeps the computed map, so a re-apply
    // of the same settings (the Print button runs one) does not throw the finished slice away.
    if (auto *incoming_map = new_full_config.option<ConfigOptionInts>("filament_map")) {
        if (keep_sliced_filament_map(incoming_map->values, m_filament_map_input, m_config.filament_map.values))
            incoming_map->values = m_config.filament_map.values;
        else
            m_filament_map_input = incoming_map->values;
        // Flow variants PR 1: the X2D's per-filament retraction values for the map the slice will use (the kept sliced
        // map matches what realign_printer_variants_to_filament_map wrote, so a re-apply sees no difference).
        if (printer_variant_layout)
            apply_printer_variant_layout(new_full_config, *printer_variant_layout, incoming_map->values);
    }
    const bool per_filament_printer_values = printer_variant_layout != nullptr;
    {
        std::scoped_lock<std::mutex> lock(m_printer_variant_layout_mutex);
        m_printer_variant_layout = std::move(printer_variant_layout);
    }
    // The same for filament_volume_type, which the slice derives from that computed map on a dual-nozzle
    // printer with High Flow support (owner decision D2). An unchanged input keeps the derived types, so
    // re-applying the same settings does not invalidate every step (filament_volume_type invalidates all).
    if (auto *incoming_types = new_full_config.option<ConfigOptionEnumsGeneric>("filament_volume_type")) {
        if (keep_sliced_filament_map(incoming_types->values, m_filament_volume_type_input, m_config.filament_volume_type.values))
            incoming_types->values = m_config.filament_volume_type.values;
        else
            m_filament_volume_type_input = incoming_types->values;
        // The slots of the rack's own processes for those types, as follow_nozzle_flow_types() left them.
        follow_filament_flow_in_process_slots(new_full_config);
    }

    // Mixed nozzle sizes (owner hand test 2026-12-02): when only bigger nozzles print on the bed, the first layer is sized
    // for them, here, so slicing, brim, skirt, the prime tower and the G-code all read one value. Runs after the filament
    // map is final; the model decides it, so a moved or repainted part changes it and invalidates like any edit.
    m_mixed_bed_first_layer = mixed_plate_bed_first_layer(model, new_full_config);
    if (m_mixed_bed_first_layer.raised()) {
        new_full_config.option<ConfigOptionFloat>("initial_layer_print_height", true)->value = m_mixed_bed_first_layer.height;
        BOOST_LOG_TRIVIAL(info) << "[adaptive_merge] first layer " << m_mixed_bed_first_layer.original << " -> "
                                << m_mixed_bed_first_layer.height << " mm: only nozzles of " << m_mixed_bed_first_layer.nozzle_diameter
                                << " mm and up print on the bed";
    }

    // Find modified keys of the various configs. Resolve overrides extruder retract values by filament profiles.
    DynamicPrintConfig   filament_overrides;
    //BBS: add plate index
    t_config_option_keys print_diff       = print_config_diffs(m_config, new_full_config, filament_overrides, this->m_plate_index,
                                                               per_filament_printer_values);
    t_config_option_keys full_config_diff = full_print_config_diffs(m_full_print_config, new_full_config, this->m_plate_index);
    m_last_apply_changed_keys             = print_diff;
    if (!print_diff.empty() && this->is_step_done(psGCodeExport)) {
        // A finished slice is about to be thrown away: say by what, so the next "why did my slice
        // reset" is answered by the log (warning level survives the default log filter).
        std::string keys;
        for (size_t i = 0; i < print_diff.size() && i < 12; ++i)
            keys += (i ? ", " : "") + print_diff[i];
        if (print_diff.size() > 12)
            keys += ", ...";
        BOOST_LOG_TRIVIAL(warning) << "Print::apply: plate " << this->m_plate_index + 1 << " sliced result invalidated by " << keys;
    }
    // Collect changes to object and region configs.
    t_config_option_keys object_diff      = m_default_object_config.diff(new_full_config);
    t_config_option_keys region_diff      = m_default_region_config.diff(new_full_config);

    // Do not use the ApplyStatus as we will use the max function when updating apply_status.
    unsigned int apply_status = APPLY_STATUS_UNCHANGED;
    auto update_apply_status = [&apply_status](bool invalidated)
        { apply_status = std::max<unsigned int>(apply_status, invalidated ? APPLY_STATUS_INVALIDATED : APPLY_STATUS_CHANGED); };
    if (! (print_diff.empty() && object_diff.empty() && region_diff.empty())) {
        update_apply_status(false);
        //BBS: add more logs
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got print_diff %1%, object_diff %2%, region_diff %3%, set status to APPLY_STATUS_CHANGED")%print_diff.size() %object_diff.size() %region_diff.size();
    }

    // Grab the lock for the Print / PrintObject milestones.
	std::scoped_lock<std::mutex> lock(this->state_mutex());

    // The device-owned AMS inventory only feeds filament grouping, so a changed payload invalidates
    // the grouping steps (upstream Orca #17195).
    if (m_extruder_filament_info_pending && this->install_pending_extruder_filament_info_unguarded())
        update_apply_status(true);

    // The following call may stop the background processing.
    if (! print_diff.empty())
        update_apply_status(this->invalidate_state_by_config_options(new_full_config, print_diff));
    // The grouping keeps a map decided before slicing and makes its own otherwise.
    if (m_filament_map_decided != !decided.empty()) {
        update_apply_status(this->invalidate_steps({ psWipeTower, psSkirtBrim }));
        m_filament_map_decided = !decided.empty();
    }
    m_decided_filament_map = decided;
    // EdgeSlicer print modes: the print_mode keys are in print_diff, so a change has stopped the background work above.
    // The object and region configs are built again below with the mode's one filament (as after a filament count change).
    const bool print_mode_changed = new_print_mode != m_print_mode;
    m_print_mode = new_print_mode;
    PrintModeForcedFilamentScope print_mode_scope(m_print_mode.forced() ? m_print_mode.filament + 1 : 0);
    // Bambu Studio 2.9.1: the Type 1 tower's first layer purges at initial_layer_flow_ratio (here the region option
    // bottom_solid_infill_flow_ratio, otherwise read at G-code export only), so the tower is generated again.
    if (std::find(region_diff.begin(), region_diff.end(), "bottom_solid_infill_flow_ratio") != region_diff.end())
        update_apply_status(this->invalidate_step(psWipeTower));

    // Apply variables to placeholder parser. The placeholder parser is used by G-code export,
    // which should be stopped if print_diff is not empty.
    size_t num_extruders  = m_config.filament_diameter.size();
    bool   num_extruders_changed  = false;
    if (! full_config_diff.empty()) {
        //BBS: add more logs
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: found full_config_diff changed.")%__LINE__;
        update_apply_status(this->invalidate_step(psGCodeExport));
        m_placeholder_parser.clear_config();
        // clear_config() wiped the constructor-set "version"; restore it for custom G-code.
        m_placeholder_parser.set("version", std::string(Snapmaker_VERSION));
        // Set the profile aliases for the PrintBase::output_filename()
		m_placeholder_parser.set("print_preset",              new_full_config.option("print_settings_id")->clone());
		m_placeholder_parser.set("filament_preset",           new_full_config.option("filament_settings_id")->clone());
		m_placeholder_parser.set("printer_preset",            new_full_config.option("printer_settings_id")->clone());
		// We want the filament overrides to be applied over their respective extruder parameters by the PlaceholderParser.
		// see "Placeholders do not respect filament overrides." GH issue #3649
		m_placeholder_parser.apply_config(filament_overrides);
	    // It is also safe to change m_config now after this->invalidate_state_by_config_options() call.
	    m_config.apply_only(new_full_config, print_diff, true);
	    //FIXME use move semantics once ConfigBase supports it.
        // Some filament_overrides may contain values different from new_full_config, but equal to m_config.
        // As long as these config options don't reallocate memory when copying, we are safe overriding a value, which is in use by a worker thread.
	    m_config.apply(filament_overrides);
	    // Handle changes to object config defaults
	    m_default_object_config.apply_only(new_full_config, object_diff, true);
	    // Handle changes to regions config defaults
	    m_default_region_config.apply_only(new_full_config, region_diff, true);
        //m_full_print_config = std::move(new_full_config);
        m_full_print_config = new_full_config;
        if (num_extruders  != m_config.filament_diameter.size()) {
            num_extruders  = m_config.filament_diameter.size();
            num_extruders_changed  = true;
        }
    }
    if (print_mode_changed)
        num_extruders_changed = true;

    int   mixed_gradient_mode   = 0;
    float mixed_height_lower    = 0.04f;
    float mixed_height_upper    = 0.16f;
    bool  mixed_advanced_dither = false;
    float mixed_pointillism_pixel_size = 0.f;
    float mixed_pointillism_line_gap   = 0.f;
    float mixed_surface_indentation    = 0.f;
    std::string mixed_custom_definitions;
    if (new_full_config.has("mixed_filament_gradient_mode")) {
        if (const ConfigOptionBool *opt = new_full_config.option<ConfigOptionBool>("mixed_filament_gradient_mode"))
            mixed_gradient_mode = opt->value ? 1 : 0;
        else
            mixed_gradient_mode = new_full_config.opt_int("mixed_filament_gradient_mode");
    }
    if (new_full_config.has("mixed_filament_height_lower_bound"))
        mixed_height_lower = float(new_full_config.opt_float("mixed_filament_height_lower_bound"));
    if (new_full_config.has("mixed_filament_height_upper_bound"))
        mixed_height_upper = float(new_full_config.opt_float("mixed_filament_height_upper_bound"));
    if (new_full_config.has("mixed_filament_advanced_dithering")) {
        if (const ConfigOptionBool *opt = new_full_config.option<ConfigOptionBool>("mixed_filament_advanced_dithering"))
            mixed_advanced_dither = opt->value;
        else
            mixed_advanced_dither = (new_full_config.opt_int("mixed_filament_advanced_dithering") != 0);
    }
    if (new_full_config.has("mixed_filament_pointillism_pixel_size"))
        mixed_pointillism_pixel_size = float(new_full_config.opt_float("mixed_filament_pointillism_pixel_size"));
    if (new_full_config.has("mixed_filament_pointillism_line_gap"))
        mixed_pointillism_line_gap = float(new_full_config.opt_float("mixed_filament_pointillism_line_gap"));
    if (new_full_config.has("mixed_filament_surface_indentation"))
        mixed_surface_indentation = float(new_full_config.opt_float("mixed_filament_surface_indentation"));
    if (new_full_config.has("mixed_filament_definitions"))
        mixed_custom_definitions = new_full_config.opt_string("mixed_filament_definitions");

    mixed_gradient_mode = std::clamp(mixed_gradient_mode, 0, 1);
    mixed_height_lower  = std::max(0.01f, mixed_height_lower);
    mixed_height_upper  = std::max(mixed_height_lower, mixed_height_upper);
    mixed_pointillism_pixel_size = std::max(0.f, mixed_pointillism_pixel_size);
    mixed_pointillism_line_gap   = std::max(0.f, mixed_pointillism_line_gap);
    mixed_surface_indentation    = std::clamp(mixed_surface_indentation, -2.f, 2.f);

    BOOST_LOG_TRIVIAL(info) << "Print::apply mixed settings"
                            << ", gradient_mode=" << mixed_gradient_mode
                            << ", lower=" << mixed_height_lower
                            << ", upper=" << mixed_height_upper
                            << ", advanced_dither=" << (mixed_advanced_dither ? 1 : 0)
                            << ", pointillism_pixel_size=" << mixed_pointillism_pixel_size
                            << ", pointillism_line_gap=" << mixed_pointillism_line_gap
                            << ", surface_indentation=" << mixed_surface_indentation
                            << ", custom_definitions_len=" << mixed_custom_definitions.size()
                            << ", physical_extruders=" << num_extruders;

    // Regenerate mixed (virtual) filaments from physical filament colours and
    // re-apply user custom mixed definitions.
    std::vector<std::string> physical_filament_colors = m_config.filament_colour.values;
    physical_filament_colors.resize(num_extruders, "#26A69A");
    m_mixed_filament_mgr.clear_custom_entries();
    m_mixed_filament_mgr.auto_generate(physical_filament_colors);
    m_mixed_filament_mgr.load_custom_entries(mixed_custom_definitions, physical_filament_colors);
    m_mixed_filament_mgr.apply_gradient_settings(mixed_gradient_mode,
                                                 mixed_height_lower,
                                                 mixed_height_upper,
                                                 mixed_advanced_dither);
    size_t mixed_custom_count = 0;
    for (const auto &mf : m_mixed_filament_mgr.mixed_filaments())
        if (mf.custom)
            ++mixed_custom_count;

    BOOST_LOG_TRIVIAL(info) << "Print::apply mixed manager state"
                            << ", mixed_total=" << m_mixed_filament_mgr.mixed_filaments().size()
                            << ", mixed_enabled=" << m_mixed_filament_mgr.enabled_count()
                            << ", mixed_custom=" << mixed_custom_count;
    // Total filaments = physical extruders + enabled mixed (virtual) filaments.
    // Used for extruder ID clamping so that virtual IDs are accepted.
    size_t num_total_filaments = m_mixed_filament_mgr.total_filaments(num_extruders);

    ModelObjectStatusDB model_object_status_db;

    // 1) Synchronize model objects.
    bool print_regions_reshuffled = false;
    if (model.id() != m_model.id()) {
        // Kill everything, initialize from scratch.
        // Stop background processing.
        this->call_cancel_callback();
        update_apply_status(this->invalidate_all_steps());
        for (PrintObject *object : m_objects) {
            model_object_status_db.add(*object->model_object(), ModelObjectStatus::Deleted);
			update_apply_status(object->invalidate_all_steps());
			delete object;
        }
        m_objects.clear();
        print_regions_reshuffled = true;
        m_model.assign_copy(model);
		for (const ModelObject *model_object : m_model.objects)
			model_object_status_db.add(*model_object, ModelObjectStatus::New);
    } else {
        //BBS: replace model custom gcode with current plate custom gcode
        m_model.curr_plate_index = model.curr_plate_index;
        if (m_model.get_curr_plate_custom_gcodes() != model.get_curr_plate_custom_gcodes()) {
            update_apply_status(num_extruders_changed ||
                // Tool change G-codes are applied as color changes for a single extruder printer, no need to invalidate tool ordering.
                //FIXME The tool ordering may be invalidated unnecessarily if the custom_gcode_per_print_z.mode is not applicable
                // to the active print / model state, and then it is reset, so it is being applicable, but empty, thus the effect is the same.
                (num_extruders > 1 && custom_per_printz_gcodes_tool_changes_differ(m_model.get_curr_plate_custom_gcodes().gcodes, model.get_curr_plate_custom_gcodes().gcodes)) ||
                // Shared tool pass S3 review (c): a Z holding a custom G-code is never grouped, so the groups are planned again.
                m_tool_ordering.shared_pass().watches_config ?
                // The Tool Ordering and the Wipe Tower are no more valid.
                this->invalidate_steps({ psWipeTower, psGCodeExport }) :
                // There is no change in Tool Changes stored in custom_gcode_per_print_z, therefore there is no need to update Tool Ordering.
                this->invalidate_step(psGCodeExport));
            m_model.plates_custom_gcodes[m_model.curr_plate_index] = model.get_curr_plate_custom_gcodes();
        }
        if (model_object_list_equal(m_model, model)) {
            // The object list did not change.
			for (const ModelObject *model_object : m_model.objects)
				model_object_status_db.add(*model_object, ModelObjectStatus::Old);
        } else if (model_object_list_extended(m_model, model)) {
            // Add new objects. Their volumes and configs will be synchronized later.
            //BBS: we don't need to set invalid here, we judge it by comparing the print_object list
            //update_apply_status(this->invalidate_step(psGCodeExport));
            for (const ModelObject *model_object : m_model.objects)
                model_object_status_db.add(*model_object, ModelObjectStatus::Old);
            for (size_t i = m_model.objects.size(); i < model.objects.size(); ++ i) {
                model_object_status_db.add(*model.objects[i], ModelObjectStatus::New);
                m_model.objects.emplace_back(ModelObject::new_copy(*model.objects[i]));
				m_model.objects.back()->set_model(&m_model);
            }
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: new model objects added.")%__LINE__;
        } else {
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: model object changed.")%__LINE__;
            // Reorder the objects, add new objects.
            // First stop background processing before shuffling or deleting the PrintObjects in the object list.
            this->call_cancel_callback();
            //BBS: we don't need to set invalid here, we judge it by comparing the print_object list
            //update_apply_status(this->invalidate_step(psGCodeExport));
            // Second create a new list of objects.
            std::vector<ModelObject*> model_objects_old(std::move(m_model.objects));
            m_model.objects.clear();
            m_model.objects.reserve(model.objects.size());
            auto by_id_lower = [](const ModelObject *lhs, const ModelObject *rhs){ return lhs->id() < rhs->id(); };
            std::sort(model_objects_old.begin(), model_objects_old.end(), by_id_lower);
            for (const ModelObject *mobj : model.objects) {
                auto it = std::lower_bound(model_objects_old.begin(), model_objects_old.end(), mobj, by_id_lower);
                if (it == model_objects_old.end() || (*it)->id() != mobj->id()) {
                    // New ModelObject added.
					m_model.objects.emplace_back(ModelObject::new_copy(*mobj));
					m_model.objects.back()->set_model(&m_model);
                    model_object_status_db.add(*mobj, ModelObjectStatus::New);
                } else {
                    // Existing ModelObject re-added (possibly moved in the list).
                    m_model.objects.emplace_back(*it);
                    model_object_status_db.add(*mobj, ModelObjectStatus::Moved);
                }
            }
            bool deleted_any = false;
			for (ModelObject *&model_object : model_objects_old)
                if (model_object_status_db.add_if_new(*model_object, ModelObjectStatus::Deleted))
                    deleted_any = true;
                else
                    // Do not delete this ModelObject instance.
                    model_object = nullptr;
            if (deleted_any) {
                // Delete PrintObjects of the deleted ModelObjects.
                PrintObjectPtrs print_objects_old = std::move(m_objects);
                m_objects.clear();
                m_objects.reserve(print_objects_old.size());
                for (PrintObject *print_object : print_objects_old) {
                    const ModelObjectStatus &status = model_object_status_db.get(*print_object->model_object());
                    if (status.status == ModelObjectStatus::Deleted) {
                        update_apply_status(print_object->invalidate_all_steps());
                        delete print_object;
                    } else
                        m_objects.emplace_back(print_object);
                }
                for (ModelObject *model_object : model_objects_old)
                    delete model_object;
                print_regions_reshuffled = true;
            }
        }
    }

    // 2) Map print objects including their transformation matrices.
    PrintObjectStatusDB print_object_status_db(m_objects);

    // 3) Synchronize ModelObjects & PrintObjects.
    const std::initializer_list<ModelVolumeType> solid_or_modifier_types { ModelVolumeType::MODEL_PART, ModelVolumeType::NEGATIVE_VOLUME, ModelVolumeType::PARAMETER_MODIFIER };
    const std::initializer_list<ModelVolumeType> precise_seam_types {
        ModelVolumeType::PRECISE_SEAM_CENTER, ModelVolumeType::PRECISE_SEAM_LEFT,
        ModelVolumeType::PRECISE_SEAM_RIGHT,  ModelVolumeType::PRECISE_SEAM_ENFORCED,
        ModelVolumeType::PRECISE_SEAM_BLOCKED, ModelVolumeType::PRECISE_SEAM_NEUTRAL
    };
    for (size_t idx_model_object = 0; idx_model_object < model.objects.size(); ++ idx_model_object) {
        ModelObject       &model_object        = *m_model.objects[idx_model_object];
        ModelObjectStatus &model_object_status = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(model_object));
		const ModelObject &model_object_new    = *model.objects[idx_model_object];
        if (model_object_status.status == ModelObjectStatus::New)
            // PrintObject instances will be added in the next loop.
            continue;
        // Update the ModelObject instance, possibly invalidate the linked PrintObjects.
        assert(model_object_status.status == ModelObjectStatus::Old || model_object_status.status == ModelObjectStatus::Moved);
        // Check whether a model part volume was added or removed, their transformations or order changed.
        // Only volume IDs, volume types, transformation matrices and their order are checked, configuration and other parameters are NOT checked.
        bool solid_or_modifier_differ   = model_volume_list_changed(model_object, model_object_new, solid_or_modifier_types) ||
                                          model_mmu_segmentation_data_changed(model_object, model_object_new) ||
                                          (model_object_new.is_mm_painted() && num_extruders_changed) ||
                                          model_fuzzy_skin_data_changed(model_object, model_object_new) ||
                                          model_inset_data_changed(model_object, model_object_new) ||
                                          model_open_top_data_changed(model_object, model_object_new);
        bool supports_differ            = model_volume_list_changed(model_object, model_object_new, ModelVolumeType::SUPPORT_BLOCKER) ||
                                          model_volume_list_changed(model_object, model_object_new, ModelVolumeType::SUPPORT_ENFORCER);
        bool precise_seam_differ        = model_volume_list_changed(model_object, model_object_new, precise_seam_types);
        bool layer_height_ranges_differ = ! layer_height_ranges_equal(model_object.layer_config_ranges, model_object_new.layer_config_ranges, model_object_new.layer_height_profile.empty());
        bool model_origin_translation_differ = model_object.origin_translation != model_object_new.origin_translation;
        bool brim_points_differ = model_brim_points_data_changed(model_object, model_object_new);
        auto print_objects_range        = print_object_status_db.get_range(model_object);
        // The list actually can be empty if all instances are out of the print bed.
        //assert(print_objects_range.begin() != print_objects_range.end());
        // All PrintObjects in print_objects_range shall point to the same prints_objects_regions
        if (print_objects_range.begin() != print_objects_range.end()) {
            model_object_status.print_object_regions = print_objects_range.begin()->print_object->m_shared_regions;
            model_object_status.print_object_regions->ref_cnt_inc();
        }
        if (solid_or_modifier_differ || model_origin_translation_differ || layer_height_ranges_differ ||
            ! model_object.layer_height_profile.timestamp_matches(model_object_new.layer_height_profile)) {
            // The very first step (the slicing step) is invalidated. One may freely remove all associated PrintObjects.
            model_object_status.print_object_regions_status =
                model_object_status.print_object_regions == nullptr || model_origin_translation_differ || layer_height_ranges_differ ?
                // Drop print_objects_regions.
                ModelObjectStatus::PrintObjectRegionsStatus::Invalid :
                // Reuse bounding boxes of print_objects_regions for ModelVolumes with unmodified transformation.
                ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
            for (const PrintObjectStatus &print_object_status : print_objects_range) {
                update_apply_status(print_object_status.print_object->invalidate_all_steps());
                const_cast<PrintObjectStatus&>(print_object_status).status = PrintObjectStatus::Deleted;
            }
            if (model_object_status.print_object_regions_status == ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid)
                // Drop everything from PrintObjectRegions but those VolumeExtents (of their particular ModelVolumes) that are still valid.
                print_objects_regions_invalidate_keep_some_volumes(*model_object_status.print_object_regions, model_object.volumes, model_object_new.volumes);
            else if (model_object_status.print_object_regions != nullptr)
                model_object_status.print_object_regions->clear();
            // Copy content of the ModelObject including its ID, do not change the parent.
            model_object.assign_copy(model_object_new);
        } else {
            model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::Valid;
            // Ultra (support groups): a changed group assignment invalidates the support step
            // too. It must NOT set supports_differ, which also stops background processing and
            // shuffles volumes - neither is needed here.
            if (supports_differ || model_custom_supports_data_changed(model_object, model_object_new) ||
                model_support_group_data_changed(model_object, model_object_new)) {
                // First stop background processing before shuffling or deleting the ModelVolumes in the ModelObject's list.
                if (supports_differ) {
                    this->call_cancel_callback();
                    update_apply_status(false);
                }
                // Invalidate just the supports step.
                for (const PrintObjectStatus &print_object_status : print_objects_range)
                    update_apply_status(print_object_status.print_object->invalidate_step(posSupportMaterial));
            }
            // Modifier support groups, PR 5: a 0 mm modifier group retypes the part's bottom above it
            // (detect_surfaces_type, posPerimeters), so turning one on or off re-runs that step too.
            if (model_support_group_zero_gap_changed(model_object, model_object_new))
                for (const PrintObjectStatus &print_object_status : print_objects_range)
                    update_apply_status(print_object_status.print_object->invalidate_step(posPerimeters));
            if (precise_seam_differ) {
                // First stop background processing before shuffling or deleting the ModelVolumes in the ModelObject's list.
                this->call_cancel_callback();
                update_apply_status(false);
                // Invalidate seam placement (affects G-code export). Helpers do not change wall
                // geometry, so posPerimeters stays valid.
                update_apply_status(this->invalidate_step(psGCodeExport));
            } else if (model_custom_seam_data_changed(model_object, model_object_new) ||
                       // Future-proofing: PreciseSeam does not read helper volume config yet, but a
                       // later stage that does must not silently keep stale G-code.
                       model_precise_seam_config_changed(model_object, model_object_new)) {
                update_apply_status(this->invalidate_step(psGCodeExport));
            }
            // Synchronize both families once, after cancellation and all affected-step invalidations.
            // This also handles type changes between supports and Precise Seam before copying configs below.
            if (supports_differ || precise_seam_differ)
                model_volume_list_update_supports_and_seams(model_object, model_object_new);
            if (brim_points_differ) {
                model_object.brim_points = model_object_new.brim_points;
                update_apply_status(this->invalidate_all_steps());
            }
        }
        if (! solid_or_modifier_differ) {
            // Synchronize Object's config.
            bool object_config_changed = ! model_object.config.timestamp_matches(model_object_new.config);
			if (object_config_changed)
				model_object.config.assign_config(model_object_new.config);
            if (! object_diff.empty() || object_config_changed || num_extruders_changed ) {
                PrintObjectConfig new_config = PrintObject::object_config_from_model_object(m_default_object_config, model_object, num_total_filaments );
                for (const PrintObjectStatus &print_object_status : print_object_status_db.get_range(model_object)) {
                    t_config_option_keys diff = print_object_status.print_object->config().diff(new_config);
                    if (! diff.empty()) {
                        update_apply_status(print_object_status.print_object->invalidate_state_by_config_options(print_object_status.print_object->config(), new_config, diff));
                        print_object_status.print_object->config_apply_only(new_config, diff, true);
                    }
                }
            }
            // Synchronize (just copy) the remaining data of ModelVolumes (name, config, custom supports data).
            //FIXME What to do with m_material_id?
			model_volume_list_copy_configs(model_object /* dst */, model_object_new /* src */, ModelVolumeType::MODEL_PART);
			model_volume_list_copy_configs(model_object /* dst */, model_object_new /* src */, ModelVolumeType::PARAMETER_MODIFIER);
			// Synchronize Precise Seam modifier volumes
			model_volume_list_copy_configs(model_object /* dst */, model_object_new /* src */, precise_seam_types);
            layer_height_ranges_copy_configs(model_object.layer_config_ranges /* dst */, model_object_new.layer_config_ranges /* src */);
            // Copy the ModelObject name, input_file and instances. The instances will be compared against PrintObject instances in the next step.
            model_object.name       = model_object_new.name;
            model_object.input_file = model_object_new.input_file;
            // Only refresh ModelInstances if there is any change.
            if (model_object.instances.size() != model_object_new.instances.size() ||
            	! std::equal(model_object.instances.begin(), model_object.instances.end(), model_object_new.instances.begin(), [](auto l, auto r){ return l->id() == r->id(); })) {
            	// G-code generator accesses model_object.instances to generate sequential print ordering matching the Plater object list.
            	update_apply_status(this->invalidate_step(psGCodeExport));
	            model_object.clear_instances();
	            model_object.instances.reserve(model_object_new.instances.size());
	            for (const ModelInstance *model_instance : model_object_new.instances) {
	                model_object.instances.emplace_back(new ModelInstance(*model_instance));
	                model_object.instances.back()->set_model_object(&model_object);
	            }
	        } else if (! std::equal(model_object.instances.begin(), model_object.instances.end(), model_object_new.instances.begin(),
	        		[](auto l, auto r){ return l->print_volume_state == r->print_volume_state && l->printable == r->printable &&
	        						           l->get_transformation().get_matrix().isApprox(r->get_transformation().get_matrix()); })) {
	        	// If some of the instances changed, the bounding box of the updated ModelObject is likely no more valid.
	        	// This is safe as the ModelObject's bounding box is only accessed from this function, which is called from the main thread only.
	 			model_object.invalidate_bounding_box();
	        	// Synchronize the content of instances.
	        	auto new_instance = model_object_new.instances.begin();
				for (auto old_instance = model_object.instances.begin(); old_instance != model_object.instances.end(); ++ old_instance, ++ new_instance) {
					(*old_instance)->set_transformation((*new_instance)->get_transformation());
                    (*old_instance)->print_volume_state = (*new_instance)->print_volume_state;
                    (*old_instance)->printable 		    = (*new_instance)->printable;
  				}
	        }
        }
    }

    // 4) Generate PrintObjects from ModelObjects and their instances.
    {
        this->update_shrinkage_compensation(num_extruders);
        PrintObjectPtrs print_objects_new;
        print_objects_new.reserve(std::max(m_objects.size(), m_model.objects.size()));
        bool new_objects = false;
        // Walk over all new model objects and check, whether there are matching PrintObjects.
        for (ModelObject *model_object : m_model.objects) {
            ModelObjectStatus &model_object_status = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(*model_object));
            // Orca: Updated for XYZ filament shrink compensation
            model_object_status.print_instances = print_objects_from_model_object(*model_object, this->shrinkage_compensation());
            std::vector<const PrintObjectStatus*> old;
            old.reserve(print_object_status_db.count(*model_object));
            for (const PrintObjectStatus &print_object_status : print_object_status_db.get_range(*model_object))
                if (print_object_status.status != PrintObjectStatus::Deleted)
                    old.emplace_back(&print_object_status);
            // Generate a list of trafos and XY offsets for instances of a ModelObject
            // Producing the config for PrintObject on demand, caching it at print_object_last.
            const PrintObject *print_object_last = nullptr;
            auto print_object_apply_config = [this, &print_object_last, model_object, num_total_filaments ](PrintObject *print_object) {
                print_object->config_apply(print_object_last ?
                    print_object_last->config() :
                    PrintObject::object_config_from_model_object(m_default_object_config, *model_object, num_total_filaments ));
                print_object_last = print_object;
            };
            if (old.empty()) {
                // Simple case, just generate new instances.
                for (PrintObjectTrafoAndInstances &print_instances : model_object_status.print_instances) {
                    PrintObject *print_object = new PrintObject(this, model_object, print_instances.trafo, std::move(print_instances.instances));
                    print_object_apply_config(print_object);
                    print_objects_new.emplace_back(print_object);
                    // print_object_status.emplace(PrintObjectStatus(print_object, PrintObjectStatus::New));
                    new_objects = true;
                }
                continue;
            }
            // Complex case, try to merge the two lists.
            // Sort the old lexicographically by their trafos.
            std::sort(old.begin(), old.end(), [](const PrintObjectStatus *lhs, const PrintObjectStatus *rhs){ return transform3d_lower(lhs->trafo, rhs->trafo); });
            // Merge the old / new lists.
            auto it_old = old.begin();
            for (PrintObjectTrafoAndInstances &new_instances : model_object_status.print_instances) {
				for (; it_old != old.end() && transform3d_lower((*it_old)->trafo, new_instances.trafo); ++ it_old);
				if (it_old == old.end() || ! transform3d_equal((*it_old)->trafo, new_instances.trafo)) {
                    // This is a new instance (or a set of instances with the same trafo). Just add it.
                    PrintObject *print_object = new PrintObject(this, model_object, new_instances.trafo, std::move(new_instances.instances));
                    print_object_apply_config(print_object);
                    print_objects_new.emplace_back(print_object);
                    // print_object_status.emplace(PrintObjectStatus(print_object, PrintObjectStatus::New));
                    new_objects = true;
                    if (it_old != old.end())
                        const_cast<PrintObjectStatus*>(*it_old)->status = PrintObjectStatus::Deleted;
                } else {
                    // The PrintObject already exists and the copies differ.
					PrintBase::ApplyStatus status = (*it_old)->print_object->set_instances(std::move(new_instances.instances));
                    if (status != PrintBase::APPLY_STATUS_UNCHANGED)
						update_apply_status(status == PrintBase::APPLY_STATUS_INVALIDATED);
					print_objects_new.emplace_back((*it_old)->print_object);
					const_cast<PrintObjectStatus*>(*it_old)->status = PrintObjectStatus::Reused;
				}
            }
        }
        if (m_objects != print_objects_new) {
            //BBS: add more logs
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: found print object changed.")%__LINE__;
            this->call_cancel_callback();
			update_apply_status(this->invalidate_all_steps());
            m_objects = print_objects_new;
            // Delete the PrintObjects marked as Unknown or Deleted.
            bool deleted_objects = false;
            for (const PrintObjectStatus &pos : print_object_status_db)
                if (pos.status == PrintObjectStatus::Unknown || pos.status == PrintObjectStatus::Deleted) {
                    update_apply_status(pos.print_object->invalidate_all_steps());
                    delete pos.print_object;
					deleted_objects = true;
                }
			if (new_objects || deleted_objects)
                update_apply_status(this->invalidate_steps({ psSkirtBrim, psWipeTower, psGCodeExport }));
			if (new_objects)
	            update_apply_status(false);
            print_regions_reshuffled = true;
        }
        print_object_status_db.clear();

        // BBS
        for (PrintObject* object : m_objects) {
            auto ept_iter = std::find(print_diff.begin(), print_diff.end(), "enable_prime_tower");
            if (/*object->config().adaptive_layer_height &&*/ ept_iter != print_diff.end()) {
                update_apply_status(object->invalidate_step(posSlice));
            }
        }
    }

    //BBS: check the config again
    int new_used_filaments = this->extruders(true).size();
    t_config_option_keys new_changed_keys = new_full_config.normalize_fdm_2(int(this->printed_copies_count()), new_used_filaments);
    if (new_changed_keys.size() > 0) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", got new_changed_keys, size=%1%")%new_changed_keys.size();
        for (int i = 0; i < new_changed_keys.size(); i++)
        {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", i=%1%, key=%2%")%i %new_changed_keys[i];
        }

        update_apply_status(false);

        // The following call may stop the background processing.
        update_apply_status(this->invalidate_state_by_config_options(new_full_config, new_changed_keys));

        update_apply_status(this->invalidate_step(psGCodeExport));

        if (full_config_diff.empty()) {
            //BBS: previous empty
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: full_config_diff previous empty, need to apply now.")%__LINE__;

            m_placeholder_parser.clear_config();
            // clear_config() wiped the constructor-set "version"; restore it for custom G-code.
            m_placeholder_parser.set("version", std::string(Snapmaker_VERSION));
            // Set the profile aliases for the PrintBase::output_filename()
            m_placeholder_parser.set("print_preset",              new_full_config.option("print_settings_id")->clone());
            m_placeholder_parser.set("filament_preset",           new_full_config.option("filament_settings_id")->clone());
            m_placeholder_parser.set("printer_preset",            new_full_config.option("printer_settings_id")->clone());

            //m_placeholder_parser.apply_config(filament_overrides);
        }
        // It is also safe to change m_config now after this->invalidate_state_by_config_options() call.
        m_config.apply_only(new_full_config, new_changed_keys, true);
        // Handle changes to object config defaults
        m_default_object_config.apply_only(new_full_config, new_changed_keys, true);
        // Handle changes to regions config defaults
        m_default_region_config.apply_only(new_full_config, new_changed_keys, true);
        m_full_print_config = std::move(new_full_config);
    }

    // All regions now have distinct settings.
    // Check whether applying the new region config defaults we would get different regions,
    // update regions or create regions from scratch.
    for (auto it_print_object = m_objects.begin(); it_print_object != m_objects.end();) {
        // Find the range of PrintObjects sharing the same associated ModelObject.
        auto                it_print_object_end  = it_print_object;
        PrintObject        &print_object         = *(*it_print_object);
        const ModelObject  &model_object         = *print_object.model_object();
        ModelObjectStatus  &model_object_status  = const_cast<ModelObjectStatus&>(model_object_status_db.reuse(model_object));
        PrintObjectRegions *print_object_regions = model_object_status.print_object_regions;
        // Paint Depth Stage 2 (Task 3 item 2): paint_infill_override is only meaningful once
        // paint depth is actually bounded (matches the UI greying in ConfigManipulation.cpp);
        // in "Unlimited" mode (or when the box is checked) sparse infill keeps following the
        // painted claim, i.e. today's behavior.
        const bool          paint_sparse_infill  = print_object.config().paint_infill_override.value ||
                                                     print_object.config().paint_depth_mode.value == pdmUnlimited;
        for (++ it_print_object_end; it_print_object_end != m_objects.end() && (*it_print_object)->model_object() == (*it_print_object_end)->model_object(); ++ it_print_object_end)
            assert((*it_print_object_end)->m_shared_regions == nullptr || (*it_print_object_end)->m_shared_regions == print_object_regions);
        if (print_object_regions == nullptr) {
            print_object_regions = new PrintObjectRegions{};
            model_object_status.print_object_regions = print_object_regions;
            print_object_regions->ref_cnt_inc();
        }
        std::vector<unsigned int> painting_extruders;
        const bool same_layer_mode_active = same_layer_pointillism_enabled(m_mixed_filament_mgr);
        if (const auto &volumes = print_object.model_object()->volumes;
            num_extruders > 1 && ! m_print_mode.forced() &&
            std::find_if(volumes.begin(), volumes.end(), [](const ModelVolume *v) { return ! v->mmu_segmentation_facets.empty(); }) != volumes.end()) {

            std::array<bool, static_cast<size_t>(EnforcerBlockerType::ExtruderMax) + 1> used_facet_states{};
            for (const ModelVolume *volume : volumes) {
                const std::vector<bool> &volume_used_facet_states = volume->mmu_segmentation_facets.get_data().used_states;

                assert(volume_used_facet_states.size() == used_facet_states.size());
                for (size_t state_idx = 0; state_idx < std::min(volume_used_facet_states.size(), used_facet_states.size()); ++state_idx)
                    used_facet_states[state_idx] |= volume_used_facet_states[state_idx];
            }

            size_t dropped_painted_states = 0;
            for (size_t state_idx = static_cast<size_t>(EnforcerBlockerType::Extruder1); state_idx < used_facet_states.size(); ++state_idx) {
                if (!used_facet_states[state_idx])
                    continue;
                if (state_idx <= num_total_filaments) {
                    painting_extruders.emplace_back(static_cast<unsigned int>(state_idx));
                    append_mixed_component_extruders(m_mixed_filament_mgr,
                                                     static_cast<unsigned int>(state_idx),
                                                     num_extruders,
                                                     painting_extruders);
                } else
                    ++dropped_painted_states;
            }
            std::sort(painting_extruders.begin(), painting_extruders.end());
            painting_extruders.erase(std::unique(painting_extruders.begin(), painting_extruders.end()), painting_extruders.end());

            bool expanded_all_channels_for_same_layer = false;
            if (same_layer_mode_active && !painting_extruders.empty()) {
                const unsigned int max_channel = unsigned(std::min<size_t>(num_total_filaments, size_t(EnforcerBlockerType::ExtruderMax)));
                for (unsigned int channel_id = 1; channel_id <= max_channel; ++channel_id)
                    painting_extruders.emplace_back(channel_id);
                std::sort(painting_extruders.begin(), painting_extruders.end());
                painting_extruders.erase(std::unique(painting_extruders.begin(), painting_extruders.end()), painting_extruders.end());
                expanded_all_channels_for_same_layer = true;
            }

            if (dropped_painted_states > 0) {
                BOOST_LOG_TRIVIAL(warning) << "Print::apply dropping painted extruder IDs above available filament range"
                                           << " dropped_states=" << dropped_painted_states
                                           << " physical_filaments=" << num_extruders
                                           << " total_filaments=" << num_total_filaments;
            }

            if (!painting_extruders.empty()) {
                std::string painting_ids;
                for (size_t i = 0; i < painting_extruders.size(); ++i) {
                    if (i > 0)
                        painting_ids += ",";
                    painting_ids += std::to_string(painting_extruders[i]);
                }

                const unsigned int max_painted_extruder = *std::max_element(painting_extruders.begin(), painting_extruders.end());
                if (max_painted_extruder > num_total_filaments) {
                    BOOST_LOG_TRIVIAL(warning) << "Print::apply detected painted extruder IDs above available filament range"
                                               << " painted_extruders=[" << painting_ids << "]"
                                               << " physical_filaments=" << num_extruders
                                               << " total_filaments=" << num_total_filaments
                                               << " same_layer_expand_all_channels=" << (expanded_all_channels_for_same_layer ? 1 : 0);
                } else {
                    if (same_layer_mode_active) {
                        BOOST_LOG_TRIVIAL(warning) << "Print::apply collected painted extruders"
                                                   << " painted_extruders=[" << painting_ids << "]"
                                                   << " physical_filaments=" << num_extruders
                                                   << " total_filaments=" << num_total_filaments
                                                   << " same_layer_expand_all_channels=" << (expanded_all_channels_for_same_layer ? 1 : 0);
                    } else {
                        BOOST_LOG_TRIVIAL(debug) << "Print::apply collected painted extruders"
                                                 << " painted_extruders=[" << painting_ids << "]"
                                                 << " physical_filaments=" << num_extruders
                                                 << " total_filaments=" << num_total_filaments
                                                 << " same_layer_expand_all_channels=" << (expanded_all_channels_for_same_layer ? 1 : 0);
                    }
                }
            }
        }
        if (model_object_status.print_object_regions_status == ModelObjectStatus::PrintObjectRegionsStatus::Valid) {
            // Verify that the trafo for regions & volume bounding boxes thus for regions is still applicable.
            const std::vector<Transform3d> other_trafos = trafos_of_other_shape(model_object_status.print_instances);
            auto invalidate = [it_print_object, it_print_object_end, update_apply_status]() {
                for (auto it = it_print_object; it != it_print_object_end; ++ it)
                    if ((*it)->m_shared_regions != nullptr)
                        update_apply_status((*it)->invalidate_all_steps());
            };
            if (same_layer_mode_active && !painting_extruders.empty()) {
                invalidate();
                model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
                print_regions_reshuffled = true;
            } else
            if (print_object_regions &&
                (! trafos_differ_in_rotation_by_z_and_mirroring_by_xy_only(print_object_regions->trafo_bboxes, model_object_status.print_instances.front().trafo) ||
                 ! std::equal(other_trafos.begin(), other_trafos.end(), print_object_regions->trafos_bboxes_other.begin(),
                              print_object_regions->trafos_bboxes_other.end(), transform3d_equal))) {
                invalidate();
                print_object_regions->clear();
                model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::Invalid;
                print_regions_reshuffled = true;
            } else if (print_object_regions && !painted_region_targets_match(*print_object_regions, painting_extruders)) {
                invalidate();
                model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
                print_regions_reshuffled = true;
            } else if (print_object_regions &&
                verify_update_print_object_regions(
                    print_object.model_object()->volumes,
                    m_default_region_config,
                    num_total_filaments,
                    *print_object_regions,
                    paint_sparse_infill,
                    m_mixed_filament_mgr,
                    num_extruders,
                    [it_print_object, it_print_object_end, &update_apply_status](const PrintRegionConfig &old_config, const PrintRegionConfig &new_config, const t_config_option_keys &diff_keys) {
                        for (auto it = it_print_object; it != it_print_object_end; ++it)
                            if ((*it)->m_shared_regions != nullptr)
                                update_apply_status((*it)->invalidate_state_by_config_options(old_config, new_config, diff_keys));
                    })) {
                // Regions are valid, just keep them.
            } else {
                // Regions were reshuffled.
                invalidate();
                // At least reuse layer ranges and bounding boxes of ModelVolumes.
                model_object_status.print_object_regions_status = ModelObjectStatus::PrintObjectRegionsStatus::PartiallyValid;
                print_regions_reshuffled = true;
            }
        }
        if (print_object_regions == nullptr || model_object_status.print_object_regions_status != ModelObjectStatus::PrintObjectRegionsStatus::Valid) {
            // Layer ranges with their associated configurations. Remove overlaps between the ranges
            // and create the regions from scratch.
            print_object_regions = generate_print_object_regions(
                print_object_regions,
                print_object.model_object()->volumes,
                // Orca #16491: the ranges follow the Z shrinkage compensation (upstream skips it on belt printers, which we lack).
                LayerRanges(print_object.model_object()->layer_config_ranges, this->shrinkage_compensation().z()),
                m_default_region_config,
                model_object_status.print_instances.front().trafo,
                trafos_of_other_shape(model_object_status.print_instances),
                num_total_filaments ,
                print_object.is_mm_painted() ? 0.f : float(print_object.config().xy_contour_compensation.value),
                painting_extruders,
                print_object.is_fuzzy_skin_painted(),
                paint_sparse_infill,
                m_mixed_filament_mgr,
                num_extruders);
        }
        for (auto it = it_print_object; it != it_print_object_end; ++it)
            if ((*it)->m_shared_regions) {
                assert((*it)->m_shared_regions == print_object_regions);
            } else {
                (*it)->m_shared_regions = print_object_regions;
                print_object_regions->ref_cnt_inc();
            }
        it_print_object = it_print_object_end;
    }

    if (print_regions_reshuffled) {
        // Update Print::m_print_regions from objects.
        // A std::set comparator has to be a strict weak ordering. The old predicate returned
        // "l equals r", which leaves the red-black tree free to do anything at all. Order by the
        // config hash instead - the hash is the config's identity here, so regions that hash the
        // same are the equivalent ones. (Nothing is ever inserted into this set today, so the
        // lookup below always misses and every region keeps its own id; see the design note.)
        struct cmp {
            bool operator() (const PrintRegion *l, const PrintRegion *r) const {
                if (l->config_hash() != r->config_hash())
                    return l->config_hash() < r->config_hash();
                return false;
            }
        };
        std::set<const PrintRegion*, cmp> region_set;
        m_print_regions.clear();
        PrintObjectRegions *print_object_regions = nullptr;
        for (PrintObject *print_object : m_objects)
            if (print_object_regions != print_object->m_shared_regions) {
                print_object_regions = print_object->m_shared_regions;
                for (std::unique_ptr<Slic3r::PrintRegion> &print_region : print_object_regions->all_regions)
                    if (auto it = region_set.find(print_region.get()); it == region_set.end()) {
                        int print_region_id = int(m_print_regions.size());
                        m_print_regions.emplace_back(print_region.get());
                        print_region->m_print_region_id = print_region_id;
                    } else {
                        print_region->m_print_region_id = (*it)->print_region_id();
                    }
            }
    }

    // The pre-region normalize_fdm_2 (around the object-status pass) counts used filaments
    // while a fresh PrintObject still has an empty all_regions(). A 2nd filament that only
    // appears as outer_wall_filament then looks like a 1-filament plate and
    // enable_prime_tower is cleared. Re-run that same normalize now that regions exist, so a
    // single apply (CLI / GUI Slice all on a never-viewed plate) keeps the tower. Only
    // apply/invalidate keys whose live values actually changed. Do not touch new_full_config:
    // it may already have been moved into m_full_print_config above.
    // Run this before update_slicing_parameters: turning the tower on also clears
    // independent_support_layer_height, and SlicingParameters::create_from_config reads that
    // flag. Invalidate first, then write, matching the print_diff apply at ~1521.
    if (requested_enable_prime_tower && !m_objects.empty()) {
        const int          used_after_regions = int(this->extruders(true).size());
        DynamicPrintConfig after              = m_full_print_config;
        if (auto *ept = after.option<ConfigOptionBool>("enable_prime_tower"))
            ept->value = requested_enable_prime_tower;
        t_config_option_keys keys = after.normalize_fdm_2(int(this->printed_copies_count()), used_after_regions);
        auto                 differs = [&](const t_config_option_key &key) {
            const ConfigOption *live = m_config.option(key);
            const ConfigOption *want = after.option(key);
            return live != nullptr && want != nullptr && !(*live == *want);
        };
        if (std::find(keys.begin(), keys.end(), "enable_prime_tower") == keys.end() && differs("enable_prime_tower"))
            keys.push_back("enable_prime_tower");
        keys.erase(std::remove_if(keys.begin(), keys.end(), [&](const t_config_option_key &key) { return !differs(key); }), keys.end());
        if (!keys.empty()) {
            update_apply_status(this->invalidate_state_by_config_options(after, keys));
            m_config.apply_only(after, keys, true);
            m_default_object_config.apply_only(after, keys, true);
            m_default_region_config.apply_only(after, keys, true);
            m_full_print_config.apply_only(after, keys, true);
        }
    }

    // EdgeSlicer: support interface temperatures (support_interface_nozzle_temperature). They depend on the
    // objects' support settings and on which filaments print model parts, all final here. The tower and the
    // G-code read them; a change re-runs both (the object option alone only invalidates psGCodeExport).
    {
        SupportInterfaceTemperatures resolved = this->resolve_support_interface_temperatures();
        if (resolved != m_support_interface_temperatures) {
            // Only the ignored list (warnings, read by validate()) changing needs no step re-run.
            if (resolved.temperatures != m_support_interface_temperatures.temperatures)
                update_apply_status(this->invalidate_steps({psWipeTower, psGCodeExport}));
            m_support_interface_temperatures = std::move(resolved);
        }
    }

    // Object filament overrides PR 5: the nozzle temperature deltas, after the interface temperatures (which win). The
    // obj_* keys only invalidate psGCodeExport; a change of the plate-wide deltas (case A) re-runs the tower too, which
    // heats each filament to its temperature.
    {
        ObjectTemperatureDeltas resolved = this->resolve_object_temperature_deltas();
        if (resolved != m_object_temperature_deltas) {
            if (resolved.plate != m_object_temperature_deltas.plate)
                update_apply_status(this->invalidate_steps({ psWipeTower, psGCodeExport }));
            else
                update_apply_status(this->invalidate_step(psGCodeExport));
            m_object_temperature_deltas  = std::move(resolved);
            m_printed_temperature_deltas = m_object_temperature_deltas;
            m_borrowed_support_filaments.clear();
        }
    }

    // EdgeSlicer, curved tops (review finding a): the guards in apply_curved_tops() read settings of
    // the print, the object and the other objects (supports, skirt, sequence, filaments, copies...)
    // whose change does not by itself re-run posContouring, and a block already cut the planar walls
    // under it. When anything a guard read differs from the last run, or a run was left unfinished
    // over cut walls (a cancel), regenerate the object's walls: posPerimeters invalidates the fills
    // and posContouring after it, so the block is planned again on uncut layers. Objects without
    // curved tops on are not looked at, so a print without the feature invalidates exactly as before.
    // Review r2: the record holds verdicts, not counts, and an object that was refused (walls not cut,
    // so its G-code is already the planar one) and is still refused by a setting is left alone: adding
    // a part to a plate where every part is refused re-slices nothing. (Its refusal text may then name
    // the earlier reason until the object is sliced again.) The record is read under the state mutex
    // this function holds; the slicing thread writes it under the same mutex.
    int multi_filament = -1; // computed once, for the first object that needs it
    for (PrintObject *object : m_objects) {
        if (!object->config().curved_tops_enabled.value)
            continue;
        const bool unfinished = object->curved_tops_clipped() && !object->is_step_done_unguarded(posContouring);
        bool       regenerate = unfinished;
        if (!regenerate && !object->curved_tops_guard_inputs_used().empty()) {
            if (multi_filament < 0)
                multi_filament = this->extruders(true).size() > 1 ? 1 : 0;
            const std::string now = curved_tops_guard_inputs(*object, multi_filament);
            if (object->curved_tops_guard_inputs_used() != now) {
                // P3: a change of the developer overrides (or of Developer mode) always re-plans, so the
                // warning that lists them is never stale; without overrides both tails are empty.
                const auto dev_tail = [](const std::string &record) {
                    const size_t pos = record.find(";dev=");
                    return pos == std::string::npos ? std::string() : record.substr(pos);
                };
                regenerate = object->curved_tops_clipped() || !curved_tops_blocked_by_settings(*object, multi_filament) ||
                             dev_tail(object->curved_tops_guard_inputs_used()) != dev_tail(now);
            }
        }
        if (regenerate)
            update_apply_status(object->invalidate_step(posPerimeters));
    }

    // EdgeSlicer, light wall protection: which regions get a band depends on the filaments' colours, the prime tower and
    // the filaments in use, none of which re-runs the infill by itself. All are final here.
    for (PrintObject *object : m_objects) {
        std::vector<double> depths = light_wall_band_depths(*this, *object);
        if (depths != object->m_light_wall_band_depths) {
            update_apply_status(object->invalidate_step(posPrepareInfill));
            object->m_light_wall_band_depths = std::move(depths);
        }
    }

    // Update SlicingParameters for each object where the SlicingParameters is not valid.
    // If it is not valid, then it is ensured that PrintObject.m_slicing_params is not in use
    // (posSlicing and posSupportMaterial was invalidated).
    for (PrintObject *object : m_objects)
    {
        object->update_slicing_parameters();
        m_support_used |= object->config().enable_support;
    }

#ifdef _DEBUG
    check_model_ids_equal(m_model, model);
#endif /* _DEBUG */

	//BBS: add timestamp logic
	if (apply_status != APPLY_STATUS_UNCHANGED)
		m_modified_count++;
	BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" %1%: finished,  this %2%, m_modified_count %3%, apply_status %4%, m_support_used %5%")%__LINE__ %this %m_modified_count %apply_status %m_support_used;
	return static_cast<ApplyStatus>(apply_status);
}

} // namespace Slic3r
