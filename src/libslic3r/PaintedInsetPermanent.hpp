#ifndef slic3r_PaintedInsetPermanent_hpp_
#define slic3r_PaintedInsetPermanent_hpp_

// EdgeSlicer, painted inset, "Make permanent" (tests/design_painted_inset.md, section 8): the pockets the print would have,
// cut into the mesh. They then survive an export to STL, to another slicer, or to a program that knows no painted insets.
//
// The object is sliced once, so what the print keeps back or leaves out is kept back and left out here as well. The pockets
// themselves are solids swept from the painted triangles: exact in depth, with no steps from the layers.

#include "ObjectID.hpp"
#include "TriangleMesh.hpp"

#include <functional>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class ModelObject;
class ModelVolume;

namespace PaintedInset {

struct PermanentOptions
{
    // The painted parts to do, all of them when empty.
    std::vector<ObjectID>    parts;
    // Percent done, from the calling thread.
    std::function<void(int)> progress;
    // Throws to stop.
    std::function<void()>    throw_on_cancel;
};

struct Permanent
{
    struct Part
    {
        size_t       volume{ 0 };       // index in the object
        bool         made{ false };     // its paint became the pockets; else a pocket only goes through it
        TriangleMesh mesh;              // in the coordinates of the part, as `pocket`
        TriangleMesh pocket;
        double       removed{ 0. };     // mm3, as it stands on the plate
    };
    // Why nothing can be done, for the user. Nothing else is set then.
    std::string              error;
    std::vector<Part>        parts;
    int                      made{ 0 }; // insets
    // What will not be as in the print of the painted object, one sentence each. Only what applies to this object.
    std::vector<std::string> differences;

    bool ok() const { return error.empty(); }
};

// Whether there is paint to make permanent.
bool can_make_permanent(const ModelObject &object);
// `config` is the full print config the object would be sliced with. Leaves the object as it is.
Permanent make_permanent(const ModelObject &object, const DynamicPrintConfig &config, const PermanentOptions &options = {});
// Puts the meshes in, carries the other painting over, takes the inset paint of the parts that were made permanent, and the
// inset settings of the object once no part needs them. `object` must be as it was, or a copy of it.
void apply_permanent(ModelObject &object, const Permanent &result);

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetPermanent_hpp_
