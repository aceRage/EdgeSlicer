#ifndef slic3r_AutoDrop_hpp_
#define slic3r_AutoDrop_hpp_

// Per-object Auto-Drop (Orca #11801 / #15465; tests/design_per_object_auto_drop.md).
// The rules that decide when an object is brought to the bed, kept here so they can be tested
// without the GUI. ModelObject::auto_drop is the flag; ModelObject::ensure_on_bed() honours it.

#include "Point.hpp"

#include <cstddef>
#include <optional>
#include <vector>

namespace Slic3r {

class ModelObject;

// An object whose lowest point is at least this far above the bed floats (Orca's split question uses
// the same limit, SINKING_MIN_Z_THRESHOLD).
extern const double AUTO_DROP_FLOATING_Z;

struct AutoDropRule
{
    // The instance's lowest Z before the transform (rotate, scale, mirror). An instance that was not
    // sinking before is brought to rest even when the transform pushed it below the bed. Unset for a
    // move, where only the Z after the move counts.
    std::optional<double> min_z_before;
    // SLA printers never keep a sinking object.
    bool                  sla { false };
    // An explicit "put it on the bed" action (lay on face, D10): drops also an object with Auto-Drop off.
    bool                  force { false };
};

// The Z shift the canvas applies to instance `instance_idx` after a move, rotate, scale or mirror (the
// "fix flying instances" passes of GLCanvas3D), or 0 when the instance keeps its Z:
// - Auto-Drop off (and not `rule.force`): 0;
// - a sinking instance (lowest point below the bed) stays sinking, unless `rule.sla` or it was not
//   sinking before the transform (`rule.min_z_before`);
// - otherwise minus the instance's lowest Z (convex hulls of the model parts).
double auto_drop_shift(const ModelObject &object, size_t instance_idx, const AutoDropRule &rule = {});

// Whether moving instance `instance_idx` to `moved` changes nothing in the end: the two differ in Z at most
// and the shift above puts it back where it was. Such a move is not worth an undo step.
bool auto_drop_undoes_move(const ModelObject &object, size_t instance_idx, const Transform3d &moved, const AutoDropRule &rule = {});

// Whether instance `instance_idx` of `object` floats above the bed (lowest point >= AUTO_DROP_FLOATING_Z).
bool auto_drop_floats(const ModelObject &object, size_t instance_idx = 0);

// D12: splitting an object with Auto-Drop on into pieces of which at least one floats asks once whether
// to turn Auto-Drop off for the pieces. A parent with it off hands it down without a question.
bool split_needs_auto_drop_question(const ModelObject &parent, const std::vector<ModelObject *> &pieces);

// D13: the Auto-Drop of an object merged or assembled from `sources`: off only when every source has it off.
bool merged_auto_drop(const std::vector<const ModelObject *> &sources);

// D8: the Auto-Drop of an object read from a project.
// `stored`: the <object> attribute, if any; `legacy_item_off`: Orca 2.4.x wrote auto_drop="0" on a build item
// (Orca #16633); `floats`: the object floats once placed; `keep_floating_unstored`: the project is opened
// with the "Auto-Drop imported models" preference off. Before Auto-Drop existed that preference kept
// floating objects of a project where they were, so such an object, with nothing stored, reads as off.
bool project_object_auto_drop(std::optional<bool> stored, bool legacy_item_off, bool floats, bool keep_floating_unstored);

} // namespace Slic3r

#endif // slic3r_AutoDrop_hpp_
