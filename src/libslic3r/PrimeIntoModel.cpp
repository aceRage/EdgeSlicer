#include "PrimeIntoModel.hpp"

#include "ClipperUtils.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "GCode.hpp"
#include "GCode/ObjectFilamentOverrides.hpp"
#include "GCode/SupportFilament.hpp"
#include "GCode/ToolOrdering.hpp"
#include "I18N.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "Print.hpp"

#include <algorithm>
#include <set>
#include <sstream>

//! macro used to mark string used at localization, return same string
#ifndef _L
#define _L(s) Slic3r::I18N::translate(s)
#endif

namespace Slic3r {

PrimeIntoModelState prime_into_model_state(const Print &print)
{
    PrimeIntoModelState state;
    const PrintConfig  &config = print.config();
    // Tools of their own: with one nozzle for several filaments a change has another colour to flush, not only to prime.
    if (! config.toolchange_prime_in_model.value || config.single_extruder_multi_material.value || has_virtual_tools(config) ||
        config.prime_volume.value <= 0. || print.object_towers_requested())
        return state;
    if (print.has_wipe_tower())
        return state;
    const std::vector<unsigned int> filaments = print.extruders(true);
    if (filaments.size() < 2)
        return state;
    std::set<size_t> tools;
    for (const unsigned int filament : filaments)
        if (! tools.insert(physical_extruder_for_filament(config, filament + 1)).second)
            return state;

    // Not "Flush into objects' support": it is on by default, so it says nothing about what the user wants.
    state.requested = std::any_of(print.objects().begin(), print.objects().end(),
                                  [](const PrintObject *object) { return object->config().flush_into_infill.value; });
    state.own_object_only = config.exclude_object.value;

    if (config.print_sequence.value == PrintSequence::ByObject)
        state.refusal = PrimeIntoModelState::Refusal::ByObject;
    else if (config.spiral_mode.value)
        state.refusal = PrimeIntoModelState::Refusal::SpiralVase;
    else if (print.enable_timelapse_print())
        state.refusal = PrimeIntoModelState::Refusal::SmoothTimelapse;
    return state;
}

std::string prime_into_model_refusal_text(const PrimeIntoModelState &state)
{
    if (! state.requested)
        return {};
    switch (state.refusal) {
    case PrimeIntoModelState::Refusal::ByObject:
        return _L("Tool changes are not primed in the infill when printing by object. Print by layer, or turn on the prime tower.");
    case PrimeIntoModelState::Refusal::SpiralVase:
        return _L("Tool changes are not primed in the infill in spiral vase mode, which prints none.");
    case PrimeIntoModelState::Refusal::SmoothTimelapse:
        return _L("Tool changes are not primed in the infill with a smooth timelapse, which needs the prime tower.");
    default: return {};
    }
}

bool filaments_prime_each_other(const PrintConfig &config, unsigned int a, unsigned int b)
{
    if (config.filament_soluble.get_at(a) || config.filament_soluble.get_at(b) || config.filament_is_support.get_at(a) ||
        config.filament_is_support.get_at(b))
        return false;
    if (a == b)
        return true;
    if (config.filament_type.get_at(a) != config.filament_type.get_at(b))
        return false;
    if (std::abs(nozzle_diameter_for_filament(config, a + 1) - nozzle_diameter_for_filament(config, b + 1)) > EPSILON)
        return false;
    for (const unsigned int printing : { a, b }) {
        const int temperature = get_value_at(config, config.nozzle_temperature, ConfigFlowDomain::Filament, printing);
        for (const unsigned int filament : { a, b }) {
            const int low  = config.nozzle_temperature_range_low.get_at(filament);
            const int high = config.nozzle_temperature_range_high.get_at(filament);
            // A range that is not set limits nothing.
            if (low > 0 && high >= low && (temperature < low || temperature > high))
                return false;
        }
    }
    return true;
}

bool primes_first_use(const std::string &change_gcode)
{
    return change_gcode.find("SM_PRINT_PREEXTRUDE_FILAMENT") != std::string::npos;
}

std::vector<size_t> choose_priming_parts(const std::vector<PrimingPart> &parts, double need)
{
    double total = 0.;
    for (const PrimingPart &part : parts)
        total += part.volume;
    const bool enough = total > need - EPSILON;

    std::vector<size_t> out;
    double              left = need;
    for (const PrimingPart::Kind kind : { PrimingPart::Support, PrimingPart::OwnInfill, PrimingPart::OtherInfill, PrimingPart::OwnBeforeWalls }) {
        if (kind == PrimingPart::OtherInfill && ! enough)
            continue;
        std::vector<size_t> open;
        for (size_t i = 0; i < parts.size(); ++ i)
            if (parts[i].kind == kind && parts[i].volume > 0.)
                open.push_back(i);
        std::stable_sort(open.begin(), open.end(), [&parts](size_t l, size_t r) { return parts[l].volume < parts[r].volume; });
        while (left > EPSILON && ! open.empty()) {
            auto it = std::find_if(open.begin(), open.end(), [&parts, left](size_t i) { return parts[i].volume > left - EPSILON; });
            if (it == open.end())
                it = std::prev(open.end());
            left -= parts[*it].volume;
            out.push_back(*it);
            open.erase(it);
        }
    }
    // The last part may have brought enough on its own: no small patch in another tool's infill beside it.
    for (auto it = out.begin(); it != out.end();)
        if (parts[*it].kind == PrimingPart::OtherInfill && left + parts[*it].volume < EPSILON) {
            left += parts[*it].volume;
            it = out.erase(it);
        } else
            ++ it;
    return out;
}

// Whether the lines are hidden inside the object: covered by the layers above and below.
static bool hidden_inside(const Layer &layer, const ExPolygons &exposed, const ExtrusionEntityCollection &fill)
{
    return layer.lower_layer != nullptr && layer.upper_layer != nullptr &&
           (exposed.empty() || intersection_pl(fill.as_polylines(), exposed).empty());
}

// Whether the object prints with a nozzle temperature of its own: another filament's part then has another temperature than
// filaments_prime_each_other() looked at.
static bool has_own_temperature(const PrintObject &object)
{
    return resolve_object_filament_overrides(object.config()).nozzle_temperature_delta.value_or(0) != 0;
}

static bool prints_support_body_only(const ExtrusionEntityCollection &fills)
{
    return ! fills.entities.empty() && fills.role() == erSupportMaterial;
}

// The passes of a mixed colour sublayer change tools on their own, before the layer's own tool order starts.
static bool prints_local_z_passes(const Print &print, const LayerTools &lt)
{
    for (const PrintObject *object : print.objects())
        if (const Layer *layer = object->get_layer_at_printz(lt.print_z, EPSILON); layer != nullptr)
            for (const LocalZInterval &interval : object->local_z_intervals())
                if (std::abs(interval.z_hi - layer->print_z) < EPSILON && local_z_interval_has_passes(interval, object->local_z_sublayer_plan()))
                    return true;
    return false;
}

// Whether `a` comes before `b` in the order the layer prints its filaments. `b` may be missing.
static bool prints_before(const std::vector<unsigned int> &order, unsigned int a, unsigned int b)
{
    const auto it = std::find(order.begin(), order.end(), a);
    return a != b && it != order.end() && it < std::find(order.begin(), order.end(), b);
}

// What a filament prints of an object on a layer, with nothing marked yet. Maybe: something, or it cannot be told.
enum class ObjectShare { None, Maybe, OuterWalls };

static ObjectShare object_share(const Print &print, const LayerTools &lt, const SupportReach &reach, const PrintObject &object, unsigned int filament)
{
    ObjectShare                    share = ObjectShare::None;
    const LayerToolsGradientObject gradient_scope(lt, &object);
    // A filament the layer does not schedule is replaced by another one in the export.
    const auto by = [&lt, filament](unsigned int planned) { return planned == filament || ! lt.has_extruder(planned); };
    if (const SupportLayer *layer = object.get_support_layer_at_printz(lt.print_z, EPSILON); layer != nullptr && ! layer->support_fills.entities.empty()) {
        const SupportFilaments chosen = support_layer_filaments(print, object, *layer, lt, lt.extruders, reach);
        if (by(chosen.base_filament) || by(chosen.interface_filament))
            share = ObjectShare::Maybe;
    }
    const Layer *layer = object.get_layer_at_printz(lt.print_z, EPSILON);
    if (layer == nullptr)
        return share;
    for (const LayerRegion *layerm : layer->regions()) {
        const PrintRegion &region = layerm->region();
        if (! layerm->perimeters.entities.empty()) {
            const unsigned int outer = lt.outer_wall_filament(region);
            if (outer == filament && lt.has_extruder(outer))
                return ObjectShare::OuterWalls;
            if (by(outer) || by(lt.wall_filament(region)))
                share = ObjectShare::Maybe;
        }
        for (const ExtrusionEntity *entity : layerm->fills.entities)
            if (const auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity); fill == nullptr || by(lt.extruder(*fill, region)))
                share = ObjectShare::Maybe;
    }
    return share;
}

// A mixed filament may be cut into its components along the line or by wall, which object_share() does not follow.
static bool prints_mixed_filaments(const Print &print, const LayerTools &lt)
{
    const int physical = int(print.config().filament_diameter.size());
    for (const PrintObject *object : print.objects())
        if (const Layer *layer = object->get_layer_at_printz(lt.print_z, EPSILON); layer != nullptr)
            for (const LayerRegion *layerm : layer->regions()) {
                const PrintRegionConfig &config = layerm->region().config();
                for (const int filament : { config.wall_filament.value, config.outer_wall_filament.value, config.sparse_infill_filament.value,
                                            config.solid_infill_filament.value, config.top_surface_filament.value,
                                            config.bottom_surface_filament.value, config.ironing_filament.value })
                    if (filament > physical)
                        return true;
            }
    return int(lt.extruder_override) > physical;
}

// "Exclude objects": the printer skips an object by leaving out the moves between its labels. The first copy a tool prints in
// after its change also holds the moves that end the tool change's long retraction, so skipping that copy leaves the tool
// retracted. Without priming that is so too, but the prime must not move it to another copy. So with the option on, a tool
// primes only in the copy that it starts in anyway, and only when it prints outer walls there: skipping that copy takes the
// retraction's end, the prime and the walls along together, and skipping any other copy takes nothing from this tool.
// `visits`: the copies in the export's order. Null: none.
static const PrintInstance *own_first_copy(const Print &print, const LayerTools &lt, const SupportReach &reach,
                                           const std::vector<const PrintInstance *> &visits, unsigned int incoming)
{
    if (prints_mixed_filaments(print, lt))
        return nullptr;
    for (const PrintInstance *copy : visits)
        if (const ObjectShare share = object_share(print, lt, reach, *copy->print_object, incoming); share != ObjectShare::None)
            return share == ObjectShare::OuterWalls ? copy : nullptr;
    return nullptr;
}

void WipingExtrusions::mark_priming(const Print &print, const SupportReach &reach, unsigned int incoming, double need,
                                    const std::vector<unsigned int> &order, int loaded, const std::vector<const PrintInstance *> *visits)
{
    const LayerTools  &lt     = *m_layer_tools;
    const PrintConfig &config = print.config();
    // Layers of several heights print in visits of their own.
    if (lt.shared_pass() || prints_local_z_passes(print, lt) || config.filament_soluble.get_at(incoming) || config.filament_is_support.get_at(incoming))
        return;

    struct Receiver
    {
        const PrintObject               *object = nullptr;
        const ExtrusionEntityCollection *fill   = nullptr; // null: the object's support body, of every copy
        size_t                           copy   = 0;
    };
    std::vector<Receiver>    receivers;
    std::vector<PrimingPart> parts;
    // By part: whether "Exclude objects" allows it.
    std::vector<bool>        allowed;
    const PrintInstance     *own_copy = visits != nullptr ? own_first_copy(print, lt, reach, *visits, incoming) : nullptr;
    // `donor`, whose part it is, must keep the copies that it prints in first and last on the layer: the moves around its tool
    // changes are in them. It does when it prints walls in this copy too. It also does when it is loaded already, so that no
    // tool change comes before its first copy, and prints walls in a later copy.
    const auto keeps_its_ends = [&](const PrintObject &object, unsigned int donor) {
        if (object_share(print, lt, reach, object, donor) == ObjectShare::OuterWalls)
            return true;
        return int(donor) == loaded && order.front() == donor &&
               std::any_of(std::next(std::find(visits->begin(), visits->end(), own_copy)), visits->end(), [&](const PrintInstance *later) {
                   return object_share(print, lt, reach, *later->print_object, donor) == ObjectShare::OuterWalls;
               });
    };
    const auto allow = [&](const PrintObject &object, size_t copy, unsigned int donor) {
        return visits == nullptr || (own_copy == &object.instances()[copy] && (donor == incoming || keeps_its_ends(object, donor)));
    };
    const double             filament_flow = get_value_at(config, config.filament_flow_ratio, ConfigFlowDomain::Filament, incoming);

    for (const PrintObject *object : print.objects()) {
        const Layer        *layer         = object->get_layer_at_printz(lt.print_z, EPSILON);
        const SupportLayer *support_layer = object->get_support_layer_at_printz(lt.print_z, EPSILON);
        // Support matched to the walls prints before anything that is marked here.
        if (support_layer != nullptr && support_layer->interface_by_extruder.count(incoming) > 0)
            return;

        if (support_layer != nullptr && object->config().flush_into_support.value && ! this->is_support_overridden(object) &&
            this->is_support_overriddable(erSupportMaterial, *object) && support_layer->interface_by_extruder.empty() &&
            ! support_layer->interlock_woven && support_layer->planned_filament_id <= 0 &&
            // Not on the bed, not of the raft.
            support_layer->id() > 0 && support_layer->id() >= object->slicing_parameters().raft_layers() &&
            prints_support_body_only(support_layer->support_fills) && ! has_own_temperature(*object) &&
            (! reach.active() || reach.reaches(incoming, *object, *support_layer, true, false))) {
            // Any filament of the plate may print the layers of this support above and below.
            const std::vector<unsigned int> filaments = print.extruders(true);
            const bool pinned_interface = object->config().support_interface_not_for_body.value &&
                                          int(incoming) == object->config().support_interface_filament.value - 1;
            if (! pinned_interface && std::all_of(filaments.begin(), filaments.end(), [&config, incoming](unsigned int filament) {
                    return config.filament_soluble.get_at(filament) || config.filament_is_support.get_at(filament) ||
                           filaments_prime_each_other(config, incoming, filament);
                })) {
                receivers.push_back({ object, nullptr, 0 });
                parts.push_back({ PrimingPart::Support, support_layer->support_fills.total_volume() * double(object->instances().size()) *
                                                            filament_flow * print.default_region_config().print_flow_ratio.value });
                // The support of several copies is given away as one.
                allowed.push_back(visits == nullptr ||
                                  (object->instances().size() == 1 &&
                                   allow(*object, 0, support_layer_filaments(print, *object, *support_layer, lt, lt.extruders, reach).base_filament)));
            }
        }

        if (layer == nullptr || layer->lower_layer == nullptr || layer->upper_layer == nullptr || ! object->config().flush_into_infill.value)
            continue;
        const LayerToolsGradientObject gradient_scope(lt, object);
        const ExPolygons exposed = diff_ex(layer->lslices, intersection_ex(layer->lower_layer->lslices, layer->upper_layer->lslices));
        for (const LayerRegion *layerm : layer->regions()) {
            const PrintRegion &region = layerm->region();
            const unsigned int wall   = lt.wall_filament(region);
            const unsigned int outer  = lt.outer_wall_filament(region);
            const bool infill_first   = region.config().is_infill_first.value;
            const bool walls_done     = prints_before(order, wall, incoming) && (outer == wall || prints_before(order, outer, incoming));
            for (const ExtrusionEntity *entity : layerm->fills.entities) {
                const auto *fill = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                if (fill == nullptr || fill->entities.empty() || fill->role() != erInternalInfill || fill->light_wall_band ||
                    fill->image_row_extruder_1based != 0)
                    continue;
                const unsigned int own = lt.extruder(*fill, region);
                PrimingPart        part;
                if (own == incoming)
                    // Infill first: the walls come after it anyway.
                    part.kind = infill_first || walls_done || wall != incoming ? PrimingPart::OwnInfill : PrimingPart::OwnBeforeWalls;
                else {
                    // Only infill in the walls' filament: that tool still has the walls to print, so it keeps its place on
                    // the layer. Not where the infill can be seen through an open top or bottom, and not with infill first: the
                    // infill would come either before all walls or after the ones that are to follow it.
                    if (own != wall || infill_first || ! walls_done || layerm->perimeters.entities.empty() || ! lt.has_extruder(own) ||
                        region.config().top_shell_layers.value == 0 || region.config().bottom_shell_layers.value == 0 ||
                        object->model_object()->is_open_top_painted() || has_own_temperature(*object) ||
                        ! filaments_prime_each_other(config, incoming, own))
                        continue;
                    part.kind = PrimingPart::OtherInfill;
                }
                if (! hidden_inside(*layer, exposed, *fill))
                    continue;
                part.volume = fill->total_volume() * filament_flow * region.config().print_flow_ratio.value;
                for (size_t copy = 0; copy < object->instances().size(); ++ copy)
                    if (! this->is_entity_overridden(fill, object, copy) && reach.reaches(incoming, object->instances()[copy], layer->print_z, *fill)) {
                        receivers.push_back({ object, fill, copy });
                        parts.push_back(part);
                        allowed.push_back(allow(*object, copy, own));
                    }
            }
        }
    }

    if (std::find(allowed.begin(), allowed.end(), false) != allowed.end()) {
        const auto volume = [](const std::vector<PrimingPart> &from, double wanted) {
            double out = 0.;
            for (const size_t i : choose_priming_parts(from, wanted))
                out += from[i].volume;
            return out;
        };
        const bool enough = volume(parts, need) > need - EPSILON;
        size_t     kept   = 0;
        for (size_t i = 0; i < parts.size(); ++ i)
            if (allowed[i]) {
                receivers[kept] = receivers[i];
                parts[kept ++]  = parts[i];
            }
        receivers.resize(kept);
        parts.resize(kept);
        if (enough && volume(parts, need) < need - EPSILON)
            m_priming_lost_to_exclude_object.insert(incoming);
    }

    double planned = 0.;
    for (const size_t i : choose_priming_parts(parts, need)) {
        const Receiver &receiver = receivers[i];
        if (receiver.fill == nullptr)
            this->set_support_extruder_override(receiver.object, 0, int(incoming), receiver.object->instances().size());
        else
            this->set_extruder_override(receiver.fill, receiver.object, receiver.copy, int(incoming), receiver.object->instances().size());
        planned += parts[i].volume;
    }
    if (planned > 0.)
        m_priming[incoming] = planned;
}

void plan_prime_into_model(const Print &print, ToolOrdering &ordering)
{
    const PrimeIntoModelState state = prime_into_model_state(print);
    if (ordering.empty() || ! state.active())
        return;
    const double                             need             = print.config().prime_volume.value;
    const bool                               first_use_primed = primes_first_use(print.config().change_filament_gcode.value);
    const SupportReach                       reach(print);
    const std::vector<const PrintInstance *> visits = print_object_instances_by_layer(print);
    // The start G-code loads and primes the first one. Negative: not known.
    int                    current = int(ordering.first_extruder());
    std::set<unsigned int> used { unsigned(current) };
    for (LayerTools &lt : ordering.layer_tools()) {
        if (prints_local_z_passes(print, lt)) {
            // Which tool these passes leave loaded is decided in the export.
            used.insert(lt.extruders.begin(), lt.extruders.end());
            current = -1;
            continue;
        }
        // As the export prints it: from the loaded tool on.
        const std::vector<unsigned int> order = lt.nominal_extruder_order(current);
        if (order.empty())
            continue;
        const bool known = current >= 0 || lt.fixed_extruder_order || order.size() == 1;
        for (size_t i = 0; i < order.size(); ++ i) {
            const bool first_use = used.insert(order[i]).second;
            const bool changes   = i > 0 || (current >= 0 && int(order[i]) != current);
            if (known && changes && ! (first_use && first_use_primed))
                lt.wiping_extrusions().mark_priming(print, reach, order[i], need, order, current, state.own_object_only ? &visits : nullptr);
        }
        current = known ? int(order.back()) : -1;
    }
}

std::string prime_into_model_signature(const Print &print)
{
    const PrimeIntoModelState state = prime_into_model_state(print);
    if (! state.active())
        return {};
    const PrintConfig &config = print.config();
    std::ostringstream out;
    out << config.prime_volume.value << ';' << primes_first_use(config.change_filament_gcode.value) << ';' << state.own_object_only;
    for (const unsigned int f : print.extruders(true))
        out << ';' << f << ',' << config.filament_type.get_at(f) << ',' << int(config.filament_soluble.get_at(f)) << ','
            << int(config.filament_is_support.get_at(f)) << ',' << get_value_at(config, config.nozzle_temperature, ConfigFlowDomain::Filament, f)
            << ',' << config.nozzle_temperature_range_low.get_at(f) << ',' << config.nozzle_temperature_range_high.get_at(f) << ','
            << get_value_at(config, config.filament_flow_ratio, ConfigFlowDomain::Filament, f) << ',' << nozzle_diameter_for_filament(config, f + 1);
    for (const PrintObject *object : print.objects())
        out << ';' << has_own_temperature(*object);
    // Which copy a tool starts in. Moving a copy may change it.
    if (state.own_object_only)
        for (const PrintInstance *copy : print_object_instances_by_layer(print))
            out << ';' << copy->print_object->id().id << ',' << copy - copy->print_object->instances().data();
    return out.str();
}

} // namespace Slic3r
