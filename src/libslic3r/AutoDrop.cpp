#include "AutoDrop.hpp"

#include "Model.hpp"

#include <algorithm>

namespace Slic3r {

const double AUTO_DROP_FLOATING_Z = SINKING_MIN_Z_THRESHOLD;

namespace {

// The rule of auto_drop_shift() for an instance whose lowest point is at `min_z`.
double shift_from(const ModelObject &object, double min_z, const AutoDropRule &rule)
{
    if (!object.auto_drop && !rule.force)
        return 0.;
    // The canvas passes have always skipped an exact zero ("don't call translate if the z is zero").
    if (min_z == 0.)
        return 0.;
    const bool was_resting = rule.min_z_before.has_value() && *rule.min_z_before >= SINKING_Z_THRESHOLD;
    if (rule.sla || min_z > SINKING_Z_THRESHOLD || was_resting)
        return -min_z;
    return 0.;
}

} // namespace

double auto_drop_shift(const ModelObject &object, size_t instance_idx, const AutoDropRule &rule)
{
    if (instance_idx >= object.instances.size())
        return 0.;
    // Without the flag the height is not needed.
    if (!object.auto_drop && !rule.force)
        return 0.;
    return shift_from(object, object.get_instance_min_z(instance_idx), rule);
}

bool auto_drop_undoes_move(const ModelObject &object, size_t instance_idx, const Transform3d &moved, const AutoDropRule &rule)
{
    if (instance_idx >= object.instances.size())
        return false;
    const Transform3d current  = object.instances[instance_idx]->get_matrix();
    Transform3d       expected = current;
    expected.translation().z() = moved.translation().z();
    if ((moved.matrix() - expected.matrix()).cwiseAbs().maxCoeff() > EPSILON)
        return false;
    const double dz = moved.translation().z() - current.translation().z();
    return std::abs(dz + shift_from(object, object.get_instance_min_z(instance_idx) + dz, rule)) <= EPSILON;
}

bool auto_drop_floats(const ModelObject &object, size_t instance_idx)
{
    return instance_idx < object.instances.size() && object.get_instance_min_z(instance_idx) >= AUTO_DROP_FLOATING_Z;
}

bool split_needs_auto_drop_question(const ModelObject &parent, const std::vector<ModelObject *> &pieces)
{
    if (!parent.auto_drop)
        return false;
    return std::any_of(pieces.begin(), pieces.end(), [](const ModelObject *piece) { return piece != nullptr && auto_drop_floats(*piece); });
}

bool merged_auto_drop(const std::vector<const ModelObject *> &sources)
{
    if (sources.empty())
        return true;
    return std::any_of(sources.begin(), sources.end(), [](const ModelObject *source) { return source == nullptr || source->auto_drop; });
}

bool project_object_auto_drop(std::optional<bool> stored, bool legacy_item_off, bool floats, bool keep_floating_unstored)
{
    if (stored.has_value())
        return *stored;
    if (legacy_item_off)
        return false;
    return !(floats && keep_floating_unstored);
}

} // namespace Slic3r
