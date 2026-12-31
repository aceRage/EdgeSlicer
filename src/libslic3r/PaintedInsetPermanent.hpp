#ifndef slic3r_PaintedInsetPermanent_hpp_
#define slic3r_PaintedInsetPermanent_hpp_

// EdgeSlicer, painted inset, "Apply Inset" (tests/design_painted_inset.md, section 8): the pockets the print would have,
// cut into the mesh. They then survive an export to STL, to another slicer, or to a program that knows no painted insets.
//
// The object is sliced once, so what the print keeps back or leaves out is kept back and left out here as well. The pockets
// themselves are solids swept from the painted triangles: exact in depth, with no steps from the layers.

#include "ObjectID.hpp"
#include "Point.hpp"
#include "TriangleMesh.hpp"
#include "TriangleSelector.hpp"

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
    // How often to look for places where a cut mesh touches itself, and part them.
    int                      rounds{ 16 };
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
        int          notches{ 0 };      // cut where the mesh touched itself
        bool         touches{ false };  // it still does, or that could not be found out
        // Colour paint of `pocket`, on its floors.
        TriangleSelector::TriangleSplittingData colour;
    };
    // Why nothing can be done, for the user. Nothing else is set then.
    std::string              error;
    std::vector<Part>        parts;
    int                      made{ 0 }; // insets
    // What is lost, or is not as it was asked for or as in the print of the painted object, one sentence each. Empty when all went as it should.
    std::vector<std::string> differences;
    // One sentence to show after the cut, empty when there is nothing to tell: a mesh still touches itself.
    std::string              warning;

    bool ok() const { return error.empty(); }
};

// Whether there is paint to apply.
bool can_make_permanent(const ModelObject &object);
// `config` is the full print config the object would be sliced with. Leaves the object as it is.
Permanent make_permanent(const ModelObject &object, const DynamicPrintConfig &config, const PermanentOptions &options = {});
// Puts the meshes in, carries the other painting over, takes the inset paint of the parts it was applied to, and the
// inset settings of the object once no part needs them. A cut part is no text, SVG or copy of a file any more: making it again from
// those would lose the pockets. `object` must be as it was, or a copy of it.
void apply_permanent(ModelObject &object, const Permanent &result);

// The last step for each part, on its own for the tests: parts the places where a closed mesh touches itself, by notches of a few
// hundredths of a mm. `to_mesh` turns mm on the plate into the coordinates of the mesh.
struct Parted
{
    indexed_triangle_set its;
    int                  notches{ 0 };
    bool                 touches{ false }; // still, or it could not be checked
};
Parted part_contacts(const indexed_triangle_set &its, const Matrix3d &to_mesh, int rounds, const std::function<void()> &throw_on_cancel = {});

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetPermanent_hpp_
